/* host/share.c's /.henge/ endpoints as the helpers in macOS use them, over its Unix socket: the clipboard as typed items
   and as plain text (the first helper), the status the menu bar helper shows, its pause request, and its download. */
#include "../host/share.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int failures, checks;
static void check(const char *what, int ok) {
    checks++;
    if (!ok) {
        failures++;
        printf("  FAIL %s\n", what);
    }
}

static char sock_path[200];

/* One request; the response's status, headers and body (malloc'd). */
static int http(const char *method, const char *path, const char *headers, const void *body, size_t len, char *head_out,
                size_t head_n, char **body_out, size_t *body_len) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", sock_path);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) return -1;
    char req[1024];
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: 10.0.2.4\r\n%sContent-Length: %zu\r\nConnection: close\r\n\r\n", method, path,
                     headers ? headers : "", len);
    write(fd, req, (size_t)n);
    if (len) write(fd, body, len);
    size_t cap = 1 << 20, got = 0;
    char *all = malloc(cap);
    for (;;) {
        if (got == cap) all = realloc(all, cap *= 2);
        ssize_t r = read(fd, all + got, cap - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    char *end = memmem(all, got, "\r\n\r\n", 4);
    int status = 0;
    if (!end || sscanf(all, "HTTP/1.1 %d", &status) != 1) {
        free(all);
        return -1;
    }
    if (head_out) snprintf(head_out, head_n, "%.*s", (int)(end - all), all);
    size_t off = (size_t)(end + 4 - all);
    if (body_out) {
        *body_out = malloc(got - off + 1);
        memcpy(*body_out, all + off, got - off);
        (*body_out)[got - off] = 0;
        *body_len = got - off;
    }
    free(all);
    return status;
}

static int sleep_reply(const char *query) {
    char path[128];
    snprintf(path, sizeof path, "/.henge/sleep?%s", query);
    return http("POST", path, "X-Henge-Helper: 1.test\r\n", NULL, 0, NULL, 0, NULL, NULL);
}

int main(void) {
    char dir[] = "/tmp/hv-share-test-XXXXXX";
    if (!mkdtemp(dir)) return 1;
    char folder[256], helper[256];
    snprintf(folder, sizeof folder, "%s/Shared", dir);
    mkdir(folder, 0755);
    snprintf(sock_path, sizeof sock_path, "%s/s.sock", dir);
    snprintf(helper, sizeof helper, "%s/helper.tar.gz", dir);
    FILE *f = fopen(helper, "wb");
    fwrite("not really a tarball", 1, 20, f);
    fclose(f);
    check("server starts", hv_share_start(folder, sock_path, NULL, NULL, NULL) == 0);
    hv_share_set_helper(helper, "1.test");

    const char *tag = "X-Henge-Helper: 1.test\r\n";
    check("preview requires helper header", http("POST", HV_PREVIEW_PATH, NULL, "{}", 2, NULL, 0, NULL, NULL) == 400);
    check("preview rejects invalid job", http("POST", HV_PREVIEW_PATH, tag, "[]", 2, NULL, 0, NULL, NULL) == 400);
    check("preview rejects query", http("POST", HV_PREVIEW_PATH "?extra", tag, "{}", 2, NULL, 0, NULL, NULL) == 400);
    char large[HV_PREVIEW_BODY + 1] = {0};
    check("preview limits body", http("POST", HV_PREVIEW_PATH, tag, large, sizeof large, NULL, 0, NULL, NULL) == 400);
    check("preview needs POST", http("GET", HV_PREVIEW_PATH, tag, NULL, 0, NULL, 0, NULL, NULL) == 404);

    /* Items: building, finding, validating. */
    size_t n = 0, len;
    const char *data;
    char *items = hv_clip_add(NULL, &n, "text", "hello", 5);
    items = hv_clip_add(items, &n, "png", "\x89PNG\0\1\2", 7);
    check("items valid", hv_clip_valid(items, n));
    check("text item", hv_clip_find(items, n, "text", &data, &len) && len == 5 && !memcmp(data, "hello", 5));
    check("png item with a NUL in it", hv_clip_find(items, n, "png", &data, &len) && len == 7 && data[4] == 0);
    check("no rtf item", !hv_clip_find(items, n, "rtf", &data, &len));
    check("truncated items invalid", !hv_clip_valid(items, n - 1));
    check("empty items invalid", !hv_clip_valid("", 0));
    check("bad length invalid", !hv_clip_valid("text\0" "99\0abc", 11));

    /* The guest's clipboard: items from the menu bar helper, which says its version. */
    int s = http("PUT", "/.henge/clipboard", "Content-Type: " HV_CLIP_ITEMS "\r\nX-Henge-Helper: 1.test\r\n", items, n, NULL, 0, NULL, NULL);
    check("items put", s == 204);
    size_t tn = 0;
    char *taken = hv_share_take_clipboard_items(&tn);
    check("items taken as sent", taken && tn == n && !memcmp(taken, items, n));
    free(taken);
    check("taken once", hv_share_take_clipboard_items(&tn) == NULL);
    char version[32];
    check("helper heard from", hv_share_helper_seen(version, sizeof version) >= 0 && !strcmp(version, "1.test"));

    /* Plain text from the first helper, and its text read back as such. */
    s = http("PUT", "/.henge/clipboard", NULL, "plain words", 11, NULL, 0, NULL, NULL);
    check("text put", s == 204);
    char *text = hv_share_take_clipboard();
    check("text taken", text && !strcmp(text, "plain words"));
    free(text);
    check("malformed items refused", http("PUT", "/.henge/clipboard", "Content-Type: " HV_CLIP_ITEMS "\r\n", "text\0" "9\0ab", 9, NULL, 0, NULL, NULL) == 400);

    /* The device's clipboard: as items with items=1, as text without. */
    hv_share_set_clipboard_items(items, n);
    char head[1024], *body = NULL;
    size_t blen = 0;
    s = http("GET", "/.henge/clipboard?items=1&since=0", NULL, NULL, 0, head, sizeof head, &body, &blen);
    check("items got", s == 200 && blen == n && !memcmp(body, items, n) && strstr(head, HV_CLIP_ITEMS) && strstr(head, "X-Henge-Seq: "));
    free(body);
    s = http("GET", "/.henge/clipboard?since=0", NULL, NULL, 0, head, sizeof head, &body, &blen);
    check("text got by the first helper", s == 200 && blen == 5 && !memcmp(body, "hello", 5));
    free(body);

    /* Status and requests. */
    hv_share_set_status("{\"battery\":50}");
    s = http("GET", "/.henge/status?since=0", "X-Henge-Helper: 1.test\r\n", NULL, 0, head, sizeof head, &body, &blen);
    check("status got", s == 200 && !strcmp(body, "{\"battery\":50}") && strstr(head, "application/json"));
    free(body);
    check("no request yet", hv_share_take_requests() == 0);
    check("pause posted", http("POST", "/.henge/pause", "X-Henge-Helper: 1.test\r\n", NULL, 0, NULL, 0, NULL, NULL) == 204);
    check("pause taken", hv_share_take_requests() == HV_SHARE_PAUSE);
    check("pause taken once", hv_share_take_requests() == 0);
    check("hide controls posted", http("POST", "/.henge/controls?do=hide", NULL, NULL, 0, NULL, 0, NULL, NULL) == 204);
    check("then show: the latest wins", http("POST", "/.henge/controls?do=show", NULL, NULL, 0, NULL, 0, NULL, NULL) == 204);
    check("auto-hide on posted", http("POST", "/.henge/controls?do=autohide-on", NULL, NULL, 0, NULL, 0, NULL, NULL) == 204);
    check("controls requests taken", hv_share_take_requests() == (HV_SHARE_SHOW_CONTROLS | HV_SHARE_AUTOHIDE_ON));
    check("unknown controls request refused", http("POST", "/.henge/controls?do=dance", NULL, NULL, 0, NULL, 0, NULL, NULL) == 400);

    hv_share_sleep_check(21, 1);
    check("stale clear ignored", sleep_reply("id=20&result=clear") == 409 && hv_share_sleep_answer() == HV_SLEEP_WAITING);
    check("malformed result ignored", sleep_reply("id=21&result=clearer") == 400 && hv_share_sleep_answer() == HV_SLEEP_WAITING);
    check("system assertion denies sleep", sleep_reply("id=21&result=system") == 204 && hv_share_sleep_answer() == HV_SLEEP_SYSTEM);
    check("replay denied", sleep_reply("id=21&result=clear") == 409 && hv_share_sleep_answer() == HV_SLEEP_SYSTEM);
    hv_share_sleep_check(22, 1);
    hv_share_cancel_sleep();
    check("input cancels permission", sleep_reply("id=22&result=clear") == 409);
    hv_share_sleep_check(23, 1);
    check("display assertion denies sleep", sleep_reply("id=23&result=display") == 204 && hv_share_sleep_answer() == HV_SLEEP_DISPLAY);
    hv_share_sleep_check(24, 1);
    check("initial clear allows sleep", sleep_reply("id=24&result=clear") == 200 && hv_share_sleep_answer() == HV_SLEEP_CLEAR);
    hv_share_sleep_check(25, 0);
    check("pre-save check cannot put the guest to sleep", sleep_reply("id=25&result=clear") == 204 && hv_share_sleep_answer() == HV_SLEEP_CLEAR);
    hv_share_sleep_check(26, 1);
    check("failed assertion lookup denies sleep", sleep_reply("id=26&result=unknown") == 204 && hv_share_sleep_answer() == HV_SLEEP_UNKNOWN);

    /* The helper's download, its version, and the install script that fetches it. */
    s = http("GET", "/.henge/helper-version", NULL, NULL, 0, NULL, 0, &body, &blen);
    check("helper version", s == 200 && !strcmp(body, "1.test"));
    free(body);
    s = http("GET", "/.henge/helper", NULL, NULL, 0, NULL, 0, &body, &blen);
    check("helper download", s == 200 && blen == 20 && !memcmp(body, "not really a tarball", 20));
    free(body);
    s = http("GET", "/.henge/install", NULL, NULL, 0, NULL, 0, &body, &blen);
    check("install script installs the menu bar app", s == 200 && strstr(body, "/.henge/helper") && strstr(body, "com.henge.helper") &&
                                                          strstr(body, "Henge Helper.app"));
    free(body);
    free(items);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
