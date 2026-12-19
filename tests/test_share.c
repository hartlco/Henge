/* host/share.c's /.henge/ endpoints as the helpers in macOS use them, over its Unix socket: the clipboard as typed items
   and as plain text (the first helper), the status the menu bar helper shows, its pause request, and its download. */
#include "../host/share.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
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
static int card;
static atomic_int attached;

static int extra(const char *name) {
    if (!atomic_load(&attached) || strcmp(name, "Field & SD")) return -ENOENT;
    int fd = dup(card);
    return fd < 0 ? -errno : fd;
}

static char *names(void) {
    char *result = calloc(1, sizeof "Field & SD" + 1);
    if (atomic_load(&attached)) strcpy(result, "Field & SD");
    return result;
}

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

/* Decode the response in place. A large listing must span chunks without dropping or repeating files. */
static int complete_listing(char *body, size_t n, unsigned count) {
    char *p = body, *out = body, *end = body + n;
    unsigned chunks = 0;
    while (p < end) {
        char *next;
        size_t length = strtoul(p, &next, 16);
        if (next == p || end - next < 4 || memcmp(next, "\r\n", 2)) return 0;
        p = next + 2;
        if (length > (size_t)(end - p - 2) || memcmp(p + length, "\r\n", 2)) return 0;
        if (!length) {
            if (p + 2 != end || chunks < 2) return 0;
            *out = 0;
            if (!strstr(body, "</D:multistatus>")) return 0;
            for (unsigned i = 0; i < count; i++) {
                char tag[64];
                snprintf(tag, sizeof tag, "<D:displayname>IMG_%04u.CR3</D:displayname>", i);
                char *match = strstr(body, tag);
                if (!match || strstr(match + 1, tag)) return 0;
            }
            return 1;
        }
        memmove(out, p, length);
        out += length;
        p += length + 2;
        chunks++;
    }
    return 0;
}

/* A camera card and the same-named ordinary folder. Expose both through the actual DAV request parser. */
static void check_photos(const char *folder) {
    const char *top = HV_PHOTO_PATH "/";
    const char *sd = HV_PHOTO_PATH "/Field%20%26%20SD/";
    const char *photo = HV_PHOTO_PATH "/Field%20%26%20SD/A%20%231.DNG";
    char head[1024], *body = NULL;
    size_t n;
    int parent = open(folder, O_RDONLY | O_DIRECTORY);
    int fd = openat(card, "A #1.DNG", O_WRONLY | O_CREAT | O_EXCL, 0600);
    struct attrlist birth = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME};
    struct timespec created = {.tv_sec = 1609459200};
    struct timeval times[2] = {{1700000000, 0}, {1700000000, 0}};
    check("different creation and modification dates", fd >= 0 && write(fd, "raw\0data", 8) == 8 &&
          !futimes(fd, times) && !fsetattrlist(fd, &birth, &created, sizeof created, 0));
    close(fd);
    check("camera metadata fixtures", !mkdirat(parent, "Field & SD", 0700) && !mkdirat(card, "DCIM", 0700) &&
          !symlinkat(folder, card, "redirect") && !symlinkat("A #1.DNG", card, "link") &&
          !mkdirat(card, "._A #1.DNG", 0700));
    atomic_store(&attached, 1);
    int s = http("OPTIONS", top, NULL, NULL, 0, head, sizeof head, NULL, NULL);
    check("import volume only advertises reads", s == 200 && strstr(head, "DAV: 1\r\n") && strstr(head, "PROPFIND") &&
          !strstr(head, "PUT") && !strstr(head, "LOCK"));
    s = http("PROPFIND", top, NULL, NULL, 0, NULL, 0, &body, &n);
    char *first = s == 207 ? strstr(body, sd) : NULL;
    check("root escapes names and lists added folder once", first && !strstr(first + 1, sd) && strstr(body, "Field &amp; SD"));
    free(body);
    for (int i = 0; i < 2; i++) {
        s = http("PROPFIND", sd, "Depth: 1\r\n", NULL, 0, NULL, 0, &body, &n);
        check("repeat card listing, no links or hidden companions", s == 207 && strstr(body, photo) && strstr(body, "DCIM/") &&
              !strstr(body, "._") && !strstr(body, "redirect") && !strstr(body, ">link<") && !strstr(body, "supportedlock"));
        free(body);
    }
    s = http("PROPFIND", sd, "Depth: 0\r\n", NULL, 0, NULL, 0, &body, &n);
    check("depth zero omits children", s == 207 && !strstr(body, photo));
    free(body);
    s = http("PROPFIND", photo, "Depth: 0\r\n", NULL, 0, NULL, 0, &body, &n);
    check("card file gets its true birth and modification times", s == 207 &&
          strstr(body, "<D:creationdate>2021-01-01T00:00:00Z</D:creationdate>") &&
          strstr(body, "<D:getlastmodified>Tue, 14 Nov 2023 22:13:20 GMT</D:getlastmodified>"));
    free(body);
    s = http("GET", photo, "Range: bytes=2-5\r\n", NULL, 0, head, sizeof head, &body, &n);
    check("range read from card", s == 206 && strstr(head, "bytes 2-5/8") && n == 4 && !memcmp(body, "w\0da", n));
    free(body);
    check("hidden companions excluded", http("GET", HV_PHOTO_PATH "/Field%20%26%20SD/._A%20%231.DNG", NULL, NULL, 0, NULL, 0, NULL, NULL) == 404);
    check("link not followed", http("GET", HV_PHOTO_PATH "/Field%20%26%20SD/link", NULL, NULL, 0, NULL, 0, NULL, NULL) == 404);
    check("linked folder not followed", http("PROPFIND", HV_PHOTO_PATH "/Field%20%26%20SD/redirect/Field%20%26%20SD", NULL, NULL, 0, NULL, 0, NULL, NULL) == 404);
    const char *writes[] = {"PUT", "DELETE", "MKCOL", "MOVE", "COPY", "LOCK", "UNLOCK", "PROPPATCH"};
    for (size_t i = 0; i < sizeof writes / sizeof *writes; i++)
        check("no writes through photo disk", http(writes[i], photo, NULL, "test", 4, NULL, 0, NULL, NULL) == 405);
    s = http("GET", photo, NULL, NULL, 0, NULL, 0, &body, &n);
    check("original bytes unchanged", s == 200 && n == 8 && !memcmp(body, "raw\0data", n));
    free(body);
    check("ordinary share is still writable", http("PUT", "/local.JPG", NULL, "jpg", 3, NULL, 0, NULL, NULL) == 201);
    check("photo view refuses MOVE destination", http("MOVE", "/local.JPG", "Destination: " HV_PHOTO_PATH "/changed\r\n",
                                                       NULL, 0, NULL, 0, NULL, NULL) == 405);
    s = http("GET", HV_PHOTO_PATH "/local.JPG", NULL, NULL, 0, NULL, 0, &body, &n);
    check("ordinary shared photo remains available", s == 200 && n == 3 && !memcmp(body, "jpg", n));
    free(body);
    enum { photos = 256 };
    for (unsigned i = 0; i < photos; i++) {
        char path[64];
        snprintf(path, sizeof path, "DCIM/IMG_%04u.CR3", i);
        int f = openat(card, path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (f < 0) break;
        close(f);
    }
    s = http("PROPFIND", HV_PHOTO_PATH "/Field%20%26%20SD/DCIM/", NULL, NULL, 0, head, sizeof head, &body, &n);
    check("large directory arrives in complete chunks", s == 207 && strstr(head, "Transfer-Encoding: chunked") &&
          complete_listing(body, n, photos));
    free(body);
    for (unsigned i = 0; i < photos; i++) {
        char path[64];
        snprintf(path, sizeof path, "DCIM/IMG_%04u.CR3", i);
        unlinkat(card, path, 0);
    }
    atomic_store(&attached, 0);
    check("removing a card withdraws its photos", http("GET", photo, NULL, NULL, 0, NULL, 0, NULL, NULL) == 404);
    unlinkat(parent, "local.JPG", 0);
    unlinkat(parent, "Field & SD", AT_REMOVEDIR);
    unlinkat(card, "A #1.DNG", 0);
    unlinkat(card, "._A #1.DNG", AT_REMOVEDIR);
    unlinkat(card, "link", 0);
    unlinkat(card, "redirect", 0);
    unlinkat(card, "DCIM", AT_REMOVEDIR);
    close(parent);
}

static int sleep_reply(const char *query) {
    char path[128];
    snprintf(path, sizeof path, "/.henge/sleep?%s", query);
    return http("POST", path, "X-Henge-Helper: 1.test\r\n", NULL, 0, NULL, 0, NULL, NULL);
}

/* Test the actual scripts returned to the Mac. PATH prevents the test shell
   from finding defaults, osascript, killall or any other host utility. */
static void check_lighter(void) {
    char *on = NULL, *off = NULL;
    size_t n, m;
    int ok = http("GET", "/.henge/lighten", NULL, NULL, 0, NULL, 0, &on, &n) == 200 &&
             http("GET", "/.henge/unlighten", NULL, NULL, 0, NULL, 0, &off, &m) == 200;
    check("Lighter scripts served", ok);
    if (ok) {
        FILE *sh = popen("/usr/bin/env -i PATH=/dev/null /bin/sh -s", "w");
        if (sh) {
            fprintf(sh, "lighten() {\n%s\n}\nunlighten() {\n%s\n}\n. ./tests/test_lighter.sh\n", on, off);
            ok = pclose(sh) == 0;
        } else ok = 0;
        check("Lighter saves and restores window effects", ok);
    }
    free(on);
    free(off);
}

typedef struct Poll {
    uint64_t seq, applied;
    int status;
} Poll;

static void *poll_paste(void *arg) {
    Poll *p = arg;
    char path[160];
    snprintf(path, sizeof path, "/.henge/clipboard?items=1&since=%llu&applied=%llu", p->seq, p->applied);
    p->status = http("GET", path, "X-Henge-Helper: 1.test\r\n", NULL, 0, NULL, 0, NULL, NULL);
    return NULL;
}

static void check_paste_write(int accepted) {
    uint64_t ticket = hv_share_begin_paste("first text");
    check("paste waits for confirmation", ticket && hv_share_paste_status(ticket) == 0);
    Poll first = {9223372036854775807ull, 0, 0};
    poll_paste(&first);
    check("fresh helper sees pending paste", first.status == 200 && hv_share_paste_status(ticket) == 0);
    Poll ack = {ticket, accepted ? ticket : 0, 0};
    pthread_t tid;
    pthread_create(&tid, NULL, poll_paste, &ack);
    for (int i = 0; i < 1000 && !hv_share_paste_status(ticket); i++) usleep(1000);
    check(accepted ? "ack after write" : "sync disabled", hv_share_paste_status(ticket) == (accepted ? 1 : -1));
    hv_share_end_paste(ticket);
    check("ended paste cannot be repeated", hv_share_paste_status(ticket) < 0);
    hv_share_set_clipboard("next");
    pthread_join(tid, NULL);
    check("poll still receives next change", ack.status == 200);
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
    char card_path[256];
    snprintf(card_path, sizeof card_path, "%s/Card", dir);
    if (mkdir(card_path, 0700) || (card = open(card_path, O_DIRECTORY | O_RDONLY)) < 0) return 1;
    check("server starts", hv_share_start(folder, sock_path, NULL, NULL, extra, names) == 0);
    hv_share_set_helper(helper, "1.test");
    check_photos(folder);
    close(card);
    rmdir(card_path);
    check_lighter();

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

    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    Poll first = {9223372036854775807ull, 0, 0};
    poll_paste(&first);
    check("initial poll ignores previous clipboard without a long wait",
          first.status == 204 && clock_gettime_nsec_np(CLOCK_MONOTONIC) - start < 1000000000);
    check_paste_write(1);
    check_paste_write(0);
    uint64_t old = hv_share_begin_paste("old");
    uint64_t current = hv_share_begin_paste("current");
    hv_share_end_paste(old);
    Poll stale = {old, old, 0};
    poll_paste(&stale);
    check("old acknowledgment cannot submit next paste", stale.status == 200 && hv_share_paste_status(old) < 0 &&
          hv_share_paste_status(current) == 0);
    hv_share_set_clipboard("new device copy");
    check("device copy supersedes pending paste", hv_share_paste_status(current) < 0);
    current = hv_share_begin_paste("current");
    s = http("PUT", "/.henge/clipboard", tag, "new guest copy", 14, NULL, 0, NULL, NULL);
    check("guest copy supersedes pending paste", s == 204 && hv_share_paste_status(current) < 0);
    current = hv_share_begin_paste("one Mac");
    Poll waiting = {current, current, 0};
    pthread_t poller;
    pthread_create(&poller, NULL, poll_paste, &waiting);
    for (int i = 0; i < 1000 && !hv_share_paste_status(current); i++) usleep(1000);
    check("old session is polling", hv_share_paste_status(current) == 1);
    hv_share_reset_session();
    hv_share_set_clipboard("another Mac");
    pthread_join(poller, NULL);
    check("switch closes old poll and drops paste", waiting.status == -1 && hv_share_paste_status(current) < 0);
    check("switch clears helper and guest copies", hv_share_agent_seen() < 0 && hv_share_helper_seen(NULL, 0) < 0 &&
          hv_share_take_clipboard() == NULL);

    /* Status and requests. */
    hv_share_set_status("{\"battery\":50}");
    s = http("GET", "/.henge/status?since=0", "X-Henge-Helper: 1.test\r\n", NULL, 0, head, sizeof head, &body, &blen);
    check("status got", s == 200 && !strcmp(body, "{\"battery\":50}") && strstr(head, "application/json"));
    free(body);
    uint32_t guest_swap = 0;
    check("old helpers report no guest pressure", hv_share_guest_memory(&guest_swap) == 0);
    http("GET", "/.henge/status?since=0&memory=1,203", NULL, NULL, 0, NULL, 0, NULL, NULL);
    check("memory requires helper", hv_share_guest_memory(&guest_swap) == 0);
    http("GET", "/.henge/status?since=0&memory=9,203", tag, NULL, 0, NULL, 0, NULL, NULL);
    check("unknown memory state ignored", hv_share_guest_memory(&guest_swap) == 0);
    http("GET", "/.henge/status?since=0&memory=4,2513", tag, NULL, 0, NULL, 0, NULL, NULL);
    check("guest pressure and swap", hv_share_guest_memory(&guest_swap) == 4 && guest_swap == 2513);
    hv_share_reset_session();
    check("guest pressure cleared on switch", hv_share_guest_memory(&guest_swap) == 0 && guest_swap == 0);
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
