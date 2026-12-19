/* The folder and clipboard a virtual Mac shares with the device it runs on.

   The folder is a small WebDAV server, because macOS has a WebDAV client built in, so it mounts like any
   network drive with nothing to install for that part. The network hands each connection the guest makes to
   10.0.2.4:80 to a Unix socket in the app's own storage: no TCP port is open, so other apps can't reach this.

   /.henge/ is not part of the folder. It has the clipboard, where the helper inside macOS (tools/henge-helper.m, the
   menu bar app; tools/henge-agent.m before it) waits for the device's clipboard and sends the guest's; the device's
   status (battery, heat, the emulation) for the helper's menu; requests from the helper (pause the Mac); and what it
   takes to install and update the helper. The read-only Henge Photos disk uses /.henge/photos/ so macOS can read
   creation dates, which the fast disk's AppleVirtIOFS driver doesn't request.

   Locks are accepted but not enforced: macOS only writes to a server that offers them, and there is one client. */
#include "share.h"

#include <copyfile.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <removefile.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define HEAD_MAX (32 * 1024)
#define SMALL_BODY_MAX (16 * 1024 * 1024) /* a clipboard, or a request's XML */
#define TEMP_PREFIX ".henge-put-"

static char root[PATH_MAX];
static HvPreviewFolder extra_folder;
static HvShareFolderNames folder_names;
static char agent_path[PATH_MAX];
static char audio_tool_path[PATH_MAX];
static char helper_path[PATH_MAX];
static char helper_version[64];

/* ---- the clipboard ---- */

/* A clipboard is a list of items (HV_CLIP_ITEMS): each a type name, a NUL, its length in decimal, a NUL, then that many
   bytes. Types: "text" (UTF-8), "rtf", "png", "url". The first helper (tools/henge-agent.m) sends and takes plain
   text, which is one "text" item here. */
static pthread_mutex_t clip_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t clip_cond = PTHREAD_COND_INITIALIZER;
static char *device_clip; /* the device's items, for the guest */
static size_t device_clip_len;
static unsigned long device_seq;
static unsigned long paste_seq;
static int paste_status;
static unsigned long share_session;
static char *guest_clip; /* the guest's items, until the device takes them */
static size_t guest_clip_len;
static time_t agent_seen;
static time_t helper_seen;
static char helper_seen_version[32];
static unsigned guest_pressure, guest_swap_mb;
static uint64_t memory_sample_ns;
static char *status_json; /* the device's status for the helper's menu */
static unsigned long status_seq;
static unsigned requests; /* from the helper: HV_SHARE_PAUSE */
static _Atomic uint64_t sleep_ticket;
static int sleep_allowed, sleep_answer;
static uint64_t sleep_deadline;

void hv_share_reset_session(void) {
    pthread_mutex_lock(&clip_mu);
    share_session++;
    free(device_clip);
    device_clip = NULL, device_clip_len = 0;
    free(guest_clip);
    guest_clip = NULL, guest_clip_len = 0;
    free(status_json);
    status_json = NULL;
    // A resumed Mac can still have an old sequence in memory, even across a process restart.
    // Give each session a fresh range below the helper's initial "skip old copies" sentinel.
    device_seq = ((unsigned long)arc4random() + 1) << 28;
    status_seq++;
    paste_seq = 0;
    requests = 0;
    agent_seen = helper_seen = 0;
    memory_sample_ns = 0;
    helper_seen_version[0] = 0;
    atomic_store(&sleep_ticket, 0);
    sleep_answer = HV_SLEEP_WAITING;
    pthread_cond_broadcast(&clip_cond);
    pthread_mutex_unlock(&clip_mu);
}

/* The next item at *at, or 0 at the end; -1 if the list is malformed. */
static int clip_next(const char *items, size_t n, size_t *at, const char **type, const char **data, size_t *len) {
    if (*at >= n) return 0;
    const char *t = items + *at, *end = items + n;
    const char *nul = memchr(t, 0, (size_t)(end - t));
    if (!nul || nul == t || nul - t > 32) return -1;
    const char *num = nul + 1, *nul2 = num < end ? memchr(num, 0, (size_t)(end - num)) : NULL;
    if (!nul2 || nul2 == num || nul2 - num > 10) return -1;
    char *stop;
    unsigned long long l = strtoull(num, &stop, 10);
    if (stop != nul2 || l > (unsigned long long)(end - (nul2 + 1))) return -1;
    *type = t, *data = nul2 + 1, *len = (size_t)l;
    *at = (size_t)(nul2 + 1 - items) + (size_t)l;
    return 1;
}

int hv_clip_valid(const void *items, size_t n) {
    size_t at = 0, len;
    const char *type, *data;
    int r, count = 0;
    while ((r = clip_next(items, n, &at, &type, &data, &len)) > 0) count++;
    return r == 0 && count > 0;
}

int hv_clip_find(const void *items, size_t n, const char *want, const char **data, size_t *len) {
    size_t at = 0;
    const char *type;
    while (clip_next(items, n, &at, &type, data, len) > 0)
        if (!strcmp(type, want)) return 1;
    return 0;
}

char *hv_clip_add(char *items, size_t *n, const char *type, const void *data, size_t len) {
    char head[48];
    int h = snprintf(head, sizeof head, "%s%c%zu%c", type, 0, len, 0);
    char *grown = realloc(items, *n + (size_t)h + len + 1);
    if (!grown) return items;
    memcpy(grown + *n, head, (size_t)h);
    memcpy(grown + *n + (size_t)h, data, len);
    *n += (size_t)h + len;
    grown[*n] = 0; /* so a text item alone also reads as a C string after it */
    return grown;
}

static unsigned long publish_clipboard(const void *items, size_t n, int paste) {
    if (!hv_clip_valid(items, n)) return 0;
    char *copy = malloc(n + 1);
    if (!copy) return 0;
    memcpy(copy, items, n);
    copy[n] = 0;
    pthread_mutex_lock(&clip_mu);
    free(device_clip);
    device_clip = copy, device_clip_len = n;
    unsigned long seq = ++device_seq;
    paste_seq = paste ? seq : 0;
    paste_status = 0;
    pthread_cond_broadcast(&clip_cond);
    pthread_mutex_unlock(&clip_mu);
    return seq;
}

void hv_share_set_clipboard_items(const void *items, size_t n) {
    publish_clipboard(items, n, 0);
}

void hv_share_set_clipboard(const char *text) {
    size_t n = 0;
    char *items = hv_clip_add(NULL, &n, "text", text, strlen(text));
    if (items) hv_share_set_clipboard_items(items, n);
    free(items);
}

uint64_t hv_share_begin_paste(const char *text) {
    if (!text || !*text || strlen(text) > SMALL_BODY_MAX - 48) return 0;
    size_t n = 0;
    char *items = hv_clip_add(NULL, &n, "text", text, strlen(text));
    unsigned long seq = items ? publish_clipboard(items, n, 1) : 0;
    free(items);
    return seq;
}

int hv_share_paste_status(uint64_t ticket) {
    pthread_mutex_lock(&clip_mu);
    int status = ticket && ticket == paste_seq ? paste_status : -1;
    pthread_mutex_unlock(&clip_mu);
    return status;
}

static void end_paste(void) {
    if (!paste_seq) return;
    paste_seq = 0;
    free(device_clip);
    device_clip = NULL, device_clip_len = 0;
}

void hv_share_end_paste(uint64_t ticket) {
    pthread_mutex_lock(&clip_mu);
    if (ticket == paste_seq) end_paste();
    pthread_mutex_unlock(&clip_mu);
}

void *hv_share_take_clipboard_items(size_t *n) {
    pthread_mutex_lock(&clip_mu);
    char *items = guest_clip;
    *n = guest_clip_len;
    guest_clip = NULL, guest_clip_len = 0;
    pthread_mutex_unlock(&clip_mu);
    return items;
}

char *hv_share_take_clipboard(void) {
    size_t n, len;
    char *items = hv_share_take_clipboard_items(&n);
    const char *data;
    char *text = items && hv_clip_find(items, n, "text", &data, &len) ? strndup(data, len) : NULL;
    free(items);
    return text;
}

long hv_share_agent_seen(void) {
    pthread_mutex_lock(&clip_mu);
    time_t last = agent_seen > helper_seen ? agent_seen : helper_seen;
    long ago = last ? (long)(time(NULL) - last) : -1;
    pthread_mutex_unlock(&clip_mu);
    return ago;
}

long hv_share_helper_seen(char *version, size_t n) {
    pthread_mutex_lock(&clip_mu);
    long ago = helper_seen ? (long)(time(NULL) - helper_seen) : -1;
    if (version && n) snprintf(version, n, "%s", helper_seen_version);
    pthread_mutex_unlock(&clip_mu);
    return ago;
}

int hv_share_guest_memory(uint32_t *swap_mb) {
    pthread_mutex_lock(&clip_mu);
    int valid = memory_sample_ns && clock_gettime_nsec_np(CLOCK_MONOTONIC) - memory_sample_ns < 40ull * 1000000000;
    *swap_mb = valid ? guest_swap_mb : 0;
    int pressure = valid ? (int)guest_pressure : 0;
    pthread_mutex_unlock(&clip_mu);
    return pressure;
}

/* The status without "busy" and "cpus" (Sharing.swift writes sorted keys, plain values): they change every few seconds
   and only Henge Helper's menu shows them, which reads them when it opens. Waking the Mac's helper for them cost it
   ~0.45% of a CPU at idle plus a menu bar redraw each time (iPad logs, builds 209-210). */
static void status_key(const char *json, char *out, size_t n) {
    if (*json != '{' || n < 3) {
        snprintf(out, n, "%s", json);
        return;
    }
    size_t o = 0;
    int any = 0;
    out[o++] = '{';
    for (const char *p = json + 1; *p && *p != '}';) { /* one flat object: member by member */
        const char *member = p;
        int in_string = 0;
        while (*p && (in_string || (*p != ',' && *p != '}'))) in_string ^= *p++ == '"';
        size_t len = (size_t)(p - member);
        if (strncmp(member, "\"busy\":", 7) && strncmp(member, "\"cpus\":", 7) && o + len + 3 < n) {
            if (any) out[o++] = ',';
            memcpy(out + o, member, len);
            o += len, any = 1;
        }
        if (*p == ',') p++;
    }
    out[o++] = '}';
    out[o] = 0;
}

void hv_share_set_status(const char *json) {
    pthread_mutex_lock(&clip_mu);
    if (!status_json || strcmp(status_json, json)) {
        char was[1024], now[1024];
        int wake = !status_json || strlen(status_json) >= sizeof was || strlen(json) >= sizeof now;
        if (!wake) {
            status_key(status_json, was, sizeof was);
            status_key(json, now, sizeof now);
            wake = strcmp(was, now) != 0;
        }
        free(status_json);
        status_json = strdup(json); /* the latest, for whoever asks */
        if (wake) {
            status_seq++;
            pthread_cond_broadcast(&clip_cond);
        }
    }
    pthread_mutex_unlock(&clip_mu);
}

unsigned hv_share_take_requests(void) {
    pthread_mutex_lock(&clip_mu);
    unsigned r = requests;
    requests = 0;
    pthread_mutex_unlock(&clip_mu);
    return r;
}

void hv_share_sleep_check(uint64_t ticket, int allow_sleep) {
    pthread_mutex_lock(&clip_mu);
    sleep_answer = HV_SLEEP_WAITING;
    sleep_allowed = allow_sleep;
    sleep_deadline = clock_gettime_nsec_np(CLOCK_MONOTONIC) + 10ull * 1000000000;
    atomic_store(&sleep_ticket, ticket);
    pthread_mutex_unlock(&clip_mu);
}

void hv_share_cancel_sleep(void) {
    // Called even for each pointer move. Never wait for the clipboard lock on the input path.
    if (atomic_load(&sleep_ticket)) atomic_store(&sleep_ticket, 0);
}

int hv_share_sleep_answer(void) {
    pthread_mutex_lock(&clip_mu);
    int answer = sleep_answer;
    pthread_mutex_unlock(&clip_mu);
    return answer;
}

void hv_share_set_helper(const char *path, const char *version) {
    snprintf(helper_path, sizeof helper_path, "%s", path ? path : "");
    snprintf(helper_version, sizeof helper_version, "%s", version ? version : "");
}

/* ---- connections ---- */

typedef struct Conn {
    int fd;
    unsigned long session;
    char buf[64 * 1024]; /* read ahead */
    size_t at, have;
} Conn;

typedef struct Request {
    char method[16];
    char target[HEAD_MAX]; /* as sent, without the query */
    char path[PATH_MAX];   /* decoded */
    char query[128];
    char destination[PATH_MAX]; /* decoded path */
    char if_header[256];
    char content_type[64];
    char helper[32];   /* X-Henge-Helper: the menu bar helper's version, on its requests */
    long long length;
    int chunked, expect_continue, close, overwrite, depth;
    long long range_from, range_to; /* -1: none */
    long chunk_left;
    int body_done;
} Request;

/* A growing string for XML. */
typedef struct Text {
    char *s;
    size_t len, cap;
} Text;

static void add(Text *t, const char *s, size_t n) {
    if (t->len + n + 1 > t->cap) {
        t->cap = (t->len + n + 1) * 2;
        t->s = realloc(t->s, t->cap);
    }
    memcpy(t->s + t->len, s, n);
    t->len += n;
    t->s[t->len] = 0;
}

static void adds(Text *t, const char *s) { add(t, s, strlen(s)); }

static void addf(Text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void addf(Text *t, const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0) add(t, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
}

static void add_xml(Text *t, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '&': adds(t, "&amp;"); break;
        case '<': adds(t, "&lt;"); break;
        case '>': adds(t, "&gt;"); break;
        case '"': adds(t, "&quot;"); break;
        default: add(t, s, 1);
        }
    }
}

static void add_url(Text *t, const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-._~/", c)) add(t, s, 1);
        else addf(t, "%%%02X", c);
    }
}

static int send_all(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, 0);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        c += w, n -= (size_t)w;
    }
    return 0;
}

static ssize_t conn_read(Conn *c, void *out, size_t n) {
    if (c->at < c->have) {
        size_t take = c->have - c->at < n ? c->have - c->at : n;
        memcpy(out, c->buf + c->at, take);
        c->at += take;
        return (ssize_t)take;
    }
    for (;;) {
        ssize_t r = recv(c->fd, out, n, 0);
        if (r < 0 && errno == EINTR) continue;
        return r;
    }
}

/* A line of a chunked body's framing. */
static int conn_line(Conn *c, char *line, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
        char ch;
        if (conn_read(c, &ch, 1) != 1) return -1;
        if (ch == '\n') {
            if (n && line[n - 1] == '\r') n--;
            line[n] = 0;
            return 0;
        }
        line[n++] = ch;
    }
    return -1;
}

/* The next piece of the request's body: >0 bytes, 0 at its end, <0 if the connection broke. */
static ssize_t body_read(Conn *c, Request *r, void *out, size_t n) {
    if (r->body_done) return 0;
    if (r->chunked) {
        if (r->chunk_left == 0) {
            char line[64];
            if (conn_line(c, line, sizeof line) != 0) return -1;
            if (!line[0] && conn_line(c, line, sizeof line) != 0) return -1; /* the CRLF ending the last chunk */
            r->chunk_left = strtol(line, NULL, 16);
            if (r->chunk_left < 0) return -1;
            if (r->chunk_left == 0) {
                while (conn_line(c, line, sizeof line) == 0 && line[0]) {} /* trailers */
                r->body_done = 1;
                return 0;
            }
        }
        size_t take = (size_t)r->chunk_left < n ? (size_t)r->chunk_left : n;
        ssize_t got = conn_read(c, out, take);
        if (got <= 0) return -1;
        r->chunk_left -= got;
        return got;
    }
    if (r->length <= 0) {
        r->body_done = 1;
        return 0;
    }
    size_t take = (unsigned long long)r->length < n ? (size_t)r->length : n;
    ssize_t got = conn_read(c, out, take);
    if (got <= 0) return -1;
    r->length -= got;
    return got;
}

static void body_ready(Conn *c, Request *r) {
    if (r->expect_continue) {
        r->expect_continue = 0;
        static const char go[] = "HTTP/1.1 100 Continue\r\n\r\n";
        send_all(c->fd, go, sizeof go - 1);
    }
}

/* Reads what is left of a body, so the connection can carry on. Returns -1 if it can't. */
static int body_discard(Conn *c, Request *r) {
    char junk[8192];
    body_ready(c, r);
    for (;;) {
        ssize_t got = body_read(c, r, junk, sizeof junk);
        if (got == 0) return 0;
        if (got < 0) return -1;
    }
}

static char *body_small(Conn *c, Request *r, size_t *len) {
    Text t = {0};
    char piece[16384];
    body_ready(c, r);
    for (;;) {
        ssize_t got = body_read(c, r, piece, sizeof piece);
        if (got < 0 || t.len + (size_t)got > SMALL_BODY_MAX) {
            free(t.s);
            return NULL;
        }
        if (got == 0) break;
        add(&t, piece, (size_t)got);
    }
    add(&t, "", 0);
    *len = t.len;
    return t.s;
}

static int respond(Conn *c, Request *r, int status, const char *reason, const char *headers, const char *body, size_t len) {
    char head[2048];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\nServer: Henge\r\nContent-Length: %zu\r\n%s%s\r\n", status, reason, len,
                     headers ? headers : "", r->close ? "Connection: close\r\n" : "");
    if (send_all(c->fd, head, (size_t)n) != 0) return -1;
    return (body && len && strcmp(r->method, "HEAD") != 0) ? send_all(c->fd, body, len) : 0;
}

static int respond_empty(Conn *c, Request *r, int status, const char *reason) {
    return respond(c, r, status, reason, NULL, NULL, 0);
}

/* ---- paths ---- */

static int hex(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-decodes a URL path, and refuses any that could leave the folder. */
static int decode_path(const char *in, char *out, size_t cap) {
    size_t n = 0;
    for (const char *p = in; *p; p++) {
        int c = (unsigned char)*p;
        if (c == '%') {
            int a = hex(p[1]), b = a < 0 ? -1 : hex(p[2]);
            if (a < 0 || b < 0) return -1;
            c = a * 16 + b;
            p += 2;
            if (c == 0) return -1;
        }
        if (n + 1 >= cap) return -1;
        out[n++] = (char)c;
    }
    out[n] = 0;
    if (out[0] != '/') return -1;
    for (const char *s = out; s; s = strchr(s + 1, '/')) {
        const char *part = s + 1, *end = strchr(part, '/');
        size_t len = end ? (size_t)(end - part) : strlen(part);
        if (len == 2 && part[0] == '.' && part[1] == '.') return -1;
    }
    return 0;
}

static int local_path(const char *path, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s%s", root, path);
    if (n < 0 || (size_t)n >= cap) return -1;
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
    return 0;
}

static int photo_path(const char *path) {
    size_t n = sizeof HV_PHOTO_PATH - 1;
    return !strncmp(path, HV_PHOTO_PATH, n) && (!path[n] || path[n] == '/');
}

/* The photo disk mirrors the fast disk's top level, including folders selected in Files. Stay relative to
   the shared directory or an independent descriptor for the selected folder. Never follow links, open
   hidden metadata (including AppleDouble companions), or keep a card open between requests. */
static int photo_open(const char *path) {
    const char *part = path + sizeof HV_PHOTO_PATH - 1;
    if (*part == '/') part++;
    for (const char *p = part; *p;) {
        if (*p == '.' || *p == '/') return -1;
        const char *slash = strchr(p, '/');
        if (!slash) break;
        p = slash + 1;
    }
    int base = -ENOENT;
    if (*part && extra_folder) {
        char name[NAME_MAX + 1];
        size_t len = strcspn(part, "/");
        if (len >= sizeof name) return -1;
        memcpy(name, part, len);
        name[len] = 0;
        base = extra_folder(name);
        if (base >= 0) part += len + (part[len] == '/');
    }
    if (base == -ENOENT) base = open(root, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW_ANY);
    if (base < 0) return -1;
    /* Open "." again for a listing. A dup would share its directory position with later requests. */
    int fd = openat(base, *part ? part : ".", O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW_ANY);
    close(base);
    return fd;
}

/* ---- the folder ---- */

static void add_entry(Text *t, const char *url_path, const char *name, const struct stat *st, int is_root) {
    int dir = S_ISDIR(st->st_mode);
    int photo = photo_path(url_path);
    char modified[64], created[64];
    struct tm tm;
    gmtime_r(&st->st_mtimespec.tv_sec, &tm);
    strftime(modified, sizeof modified, "%a, %d %b %Y %H:%M:%S GMT", &tm);
    /* Some file providers only know the modification time. This fallback affects the read-only view's
       filesystem date only. No image, EXIF field or original file date is changed. */
    time_t birth = st->st_birthtimespec.tv_sec;
    if (photo && birth <= 0) birth = st->st_mtimespec.tv_sec;
    gmtime_r(&birth, &tm);
    strftime(created, sizeof created, "%Y-%m-%dT%H:%M:%SZ", &tm);
    adds(t, "<D:response><D:href>");
    add_url(t, url_path);
    if (dir && url_path[strlen(url_path) - 1] != '/') adds(t, "/");
    adds(t, "</D:href><D:propstat><D:prop><D:displayname>");
    add_xml(t, name);
    addf(t, "</D:displayname><D:getlastmodified>%s</D:getlastmodified><D:creationdate>%s</D:creationdate>", modified, created);
    if (dir) {
        adds(t, "<D:resourcetype><D:collection/></D:resourcetype>");
    } else {
        addf(t, "<D:resourcetype/><D:getcontentlength>%lld</D:getcontentlength><D:getcontenttype>application/octet-stream</D:getcontenttype>"
                "<D:getetag>\"%llx-%llx\"</D:getetag>",
             (long long)st->st_size, (unsigned long long)st->st_size, (unsigned long long)st->st_mtimespec.tv_sec);
    }
    if (!photo)
        adds(t, "<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope><D:locktype><D:write/></D:locktype></D:lockentry></D:supportedlock>"
                "<D:lockdiscovery/>");
    if (is_root && !photo) {
        struct statfs fs;
        if (statfs(root, &fs) == 0) {
            addf(t, "<D:quota-available-bytes>%llu</D:quota-available-bytes><D:quota-used-bytes>%llu</D:quota-used-bytes>",
                 (unsigned long long)fs.f_bavail * fs.f_bsize, (unsigned long long)(fs.f_blocks - fs.f_bfree) * fs.f_bsize);
        }
    }
    adds(t, "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>");
}

static void add_child(Text *t, const char *path, const char *name, const struct stat *st) {
    char url[PATH_MAX];
    if (snprintf(url, sizeof url, "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", name) < (int)sizeof url)
        add_entry(t, url, name, st, 0);
}

/* Keep a large card's directory listing bounded. Small listings keep the ordinary Content-Length reply. */
static int photo_chunk(Conn *c, Text *t, int *started) {
    if (!*started) {
        const char header[] = "HTTP/1.1 207 Multi-Status\r\nServer: Henge\r\nContent-Type: application/xml; charset=utf-8\r\n"
                              "Transfer-Encoding: chunked\r\n\r\n";
        if (send_all(c->fd, header, sizeof header - 1)) return -1;
        *started = 1;
    }
    char size[32];
    int len = snprintf(size, sizeof size, "%zx\r\n", t->len);
    if (send_all(c->fd, size, (size_t)len) || send_all(c->fd, t->s, t->len) || send_all(c->fd, "\r\n", 2)) return -1;
    t->len = 0;
    return 0;
}

static int photo_listing(Conn *c, Request *r) {
    int fd = photo_open(r->path);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
        if (fd >= 0) close(fd);
        return respond_empty(c, r, 404, "Not Found");
    }
    const char *relative = r->path + sizeof HV_PHOTO_PATH - 1;
    int top = !*relative || !strcmp(relative, "/");
    DIR *dir = NULL;
    if (S_ISDIR(st.st_mode) && r->depth) {
        dir = fdopendir(fd);
        if (!dir) {
            close(fd);
            return respond_empty(c, r, 403, "Forbidden");
        }
    } else close(fd);

    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s", r->path);
    size_t len = strlen(path);
    if (path[len - 1] == '/') path[len - 1] = 0;
    Text t = {0};
    adds(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">");
    add_entry(&t, path, top ? HV_PHOTO_DISK : strrchr(path, '/') + 1, &st, top);
    int streamed = 0, rc = 0;
    if (dir) {
        char *names = top && folder_names && extra_folder ? folder_names() : NULL;
        for (const char *p = names; p && *p; p += strlen(p) + 1) {
            if (*p == '.') continue;
            int card = extra_folder(p);
            if (card < 0) continue;
            if (!fstat(card, &st) && S_ISDIR(st.st_mode)) add_child(&t, path, p, &st);
            close(card);
        }
        struct dirent *e;
        while ((e = readdir(dir))) {
            const char *name = e->d_name;
            if (*name == '.') continue;
            const char *p = names;
            while (p && *p && strcmp(p, name)) p += strlen(p) + 1;
            if (p && *p) continue; /* an added folder takes precedence over a local name */
            if (fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW) || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) continue;
            add_child(&t, path, name, &st);
            if (t.len >= 64 * 1024 && (rc = photo_chunk(c, &t, &streamed)) != 0) break;
        }
        free(names);
        closedir(dir);
    }
    adds(&t, "</D:multistatus>");
    if (!rc && streamed) {
        rc = photo_chunk(c, &t, &streamed);
        if (!rc) rc = send_all(c->fd, "0\r\n\r\n", 5);
    } else if (!rc) rc = respond(c, r, 207, "Multi-Status", "Content-Type: application/xml; charset=utf-8\r\n", t.s, t.len);
    free(t.s);
    return rc;
}

static int do_propfind(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    if (photo_path(r->path)) return photo_listing(c, r);
    char local[PATH_MAX];
    struct stat st;
    if (local_path(r->path, local, sizeof local) != 0 || stat(local, &st) != 0) return respond_empty(c, r, 404, "Not Found");
    Text t = {0};
    adds(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">");
    const char *slash = strrchr(r->path, '/');
    int is_root = strcmp(r->path, "/") == 0;
    add_entry(&t, r->path, is_root ? "Henge" : (slash && slash[1] ? slash + 1 : r->path), &st, is_root);
    if (S_ISDIR(st.st_mode) && r->depth != 0) {
        DIR *d = opendir(local);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strncmp(e->d_name, TEMP_PREFIX, strlen(TEMP_PREFIX))) continue;
            char child[PATH_MAX];
            struct stat cs;
            if (snprintf(child, sizeof child, "%s/%s", local, e->d_name) >= (int)sizeof child) continue;
            if (lstat(child, &cs) != 0 || !(S_ISREG(cs.st_mode) || S_ISDIR(cs.st_mode))) continue; /* no links out of the folder */
            add_child(&t, r->path, e->d_name, &cs);
        }
        if (d) closedir(d);
    }
    adds(&t, "</D:multistatus>");
    int rc = respond(c, r, 207, "Multi-Status", "Content-Type: application/xml; charset=utf-8\r\n", t.s, t.len);
    free(t.s);
    return rc;
}

static int do_proppatch(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    Text t = {0};
    adds(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>");
    add_url(&t, r->path);
    adds(&t, "</D:href><D:propstat><D:prop/><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>");
    int rc = respond(c, r, 207, "Multi-Status", "Content-Type: application/xml; charset=utf-8\r\n", t.s, t.len);
    free(t.s);
    return rc;
}

static int do_get(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    char local[PATH_MAX];
    struct stat st;
    int fd;
    if (photo_path(r->path)) fd = photo_open(r->path);
    else {
        if (local_path(r->path, local, sizeof local) != 0) return respond_empty(c, r, 404, "Not Found");
        fd = open(local, O_RDONLY | O_NOFOLLOW);
    }
    if (fd < 0 || fstat(fd, &st) != 0 || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
        if (fd >= 0) close(fd);
        return respond_empty(c, r, 404, "Not Found");
    }
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        return respond_empty(c, r, 405, "Method Not Allowed");
    }
    long long from = 0, to = st.st_size - 1;
    int partial = 0;
    if (r->range_from >= 0 || r->range_to >= 0) {
        if (r->range_from < 0) { /* the last N bytes */
            from = st.st_size > r->range_to ? st.st_size - r->range_to : 0;
        } else {
            from = r->range_from;
            if (r->range_to >= 0 && r->range_to < to) to = r->range_to;
        }
        if (from >= st.st_size && st.st_size > 0) {
            close(fd);
            char h[80];
            snprintf(h, sizeof h, "Content-Range: bytes */%lld\r\n", (long long)st.st_size);
            return respond(c, r, 416, "Range Not Satisfiable", h, NULL, 0);
        }
        partial = 1;
    }
    long long len = st.st_size ? to - from + 1 : 0;
    char modified[64];
    struct tm tm;
    gmtime_r(&st.st_mtimespec.tv_sec, &tm);
    strftime(modified, sizeof modified, "%a, %d %b %Y %H:%M:%S GMT", &tm);
    char head[1024];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %s\r\nServer: Henge\r\nContent-Length: %lld\r\nContent-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\n"
                     "Last-Modified: %s\r\nETag: \"%llx-%llx\"\r\n",
                     partial ? "206 Partial Content" : "200 OK", len, modified, (unsigned long long)st.st_size,
                     (unsigned long long)st.st_mtimespec.tv_sec);
    if (partial) n += snprintf(head + n, sizeof head - (size_t)n, "Content-Range: bytes %lld-%lld/%lld\r\n", from, to, (long long)st.st_size);
    n += snprintf(head + n, sizeof head - (size_t)n, "%s\r\n", r->close ? "Connection: close\r\n" : "");
    int rc = send_all(c->fd, head, (size_t)n);
    if (rc == 0 && strcmp(r->method, "HEAD") != 0) {
        static const size_t piece = 256 * 1024;
        char *buf = malloc(piece);
        long long at = from, left = len;
        while (rc == 0 && left > 0) {
            ssize_t got = pread(fd, buf, (size_t)left < piece ? (size_t)left : piece, at);
            if (got <= 0) rc = -1;
            else {
                rc = send_all(c->fd, buf, (size_t)got);
                at += got, left -= got;
            }
        }
        free(buf);
    }
    close(fd);
    return rc;
}

/* Into a temporary file beside it, then renamed, so a transfer cut short leaves the old file alone. */
static int do_put(Conn *c, Request *r) {
    char local[PATH_MAX], temp[PATH_MAX];
    struct stat st;
    if (local_path(r->path, local, sizeof local) != 0) {
        body_discard(c, r);
        return respond_empty(c, r, 403, "Forbidden");
    }
    int existed = stat(local, &st) == 0;
    if (existed && S_ISDIR(st.st_mode)) {
        if (body_discard(c, r) != 0) return -1;
        return respond_empty(c, r, 405, "Method Not Allowed");
    }
    char *slash = strrchr(local, '/');
    size_t dir_len = (size_t)(slash - local);
    if (snprintf(temp, sizeof temp, "%.*s/" TEMP_PREFIX "XXXXXX", (int)dir_len, local) >= (int)sizeof temp) {
        body_discard(c, r);
        return respond_empty(c, r, 414, "URI Too Long");
    }
    int fd = mkstemp(temp);
    if (fd < 0) {
        int gone = errno == ENOENT;
        if (body_discard(c, r) != 0) return -1;
        return gone ? respond_empty(c, r, 409, "Conflict") : respond_empty(c, r, 507, "Insufficient Storage");
    }
    fchmod(fd, 0644);
    body_ready(c, r);
    static const size_t piece = 256 * 1024;
    char *buf = malloc(piece);
    int full = 0;
    for (;;) {
        ssize_t got = body_read(c, r, buf, piece);
        if (got < 0) { /* the client went away: no response to give */
            close(fd);
            unlink(temp);
            free(buf);
            return -1;
        }
        if (got == 0) break;
        if (!full) {
            for (ssize_t done = 0; done < got;) {
                ssize_t w = write(fd, buf + done, (size_t)(got - done));
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) {
                    full = 1;
                    break;
                }
                done += w;
            }
        }
    }
    free(buf);
    close(fd);
    if (full || rename(temp, local) != 0) {
        unlink(temp);
        return respond_empty(c, r, 507, "Insufficient Storage");
    }
    return existed ? respond_empty(c, r, 204, "No Content") : respond_empty(c, r, 201, "Created");
}

static int remove_path(const char *local) {
    struct stat st;
    if (lstat(local, &st) != 0) return -1;
    if (S_ISDIR(st.st_mode)) return removefile(local, NULL, REMOVEFILE_RECURSIVE);
    return unlink(local);
}

static int do_delete(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    char local[PATH_MAX];
    if (strcmp(r->path, "/") == 0 || local_path(r->path, local, sizeof local) != 0) return respond_empty(c, r, 403, "Forbidden");
    if (remove_path(local) != 0) return errno == ENOENT ? respond_empty(c, r, 404, "Not Found") : respond_empty(c, r, 403, "Forbidden");
    return respond_empty(c, r, 204, "No Content");
}

static int do_mkcol(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    char local[PATH_MAX];
    if (local_path(r->path, local, sizeof local) != 0) return respond_empty(c, r, 403, "Forbidden");
    if (mkdir(local, 0755) == 0) return respond_empty(c, r, 201, "Created");
    if (errno == EEXIST) return respond_empty(c, r, 405, "Method Not Allowed");
    if (errno == ENOENT) return respond_empty(c, r, 409, "Conflict");
    return respond_empty(c, r, 403, "Forbidden");
}

static int do_move_copy(Conn *c, Request *r, int move) {
    if (body_discard(c, r) != 0) return -1;
    char from[PATH_MAX], to[PATH_MAX];
    struct stat st;
    if (!r->destination[0] || strcmp(r->path, "/") == 0 || local_path(r->path, from, sizeof from) != 0 ||
        local_path(r->destination, to, sizeof to) != 0)
        return respond_empty(c, r, 400, "Bad Request");
    if (stat(from, &st) != 0) return respond_empty(c, r, 404, "Not Found");
    int existed = stat(to, &st) == 0;
    if (existed && !r->overwrite) return respond_empty(c, r, 412, "Precondition Failed");
    if (existed && strcmp(from, to) != 0 && remove_path(to) != 0) return respond_empty(c, r, 403, "Forbidden");
    int rc = move ? rename(from, to) : copyfile(from, to, NULL, COPYFILE_ALL | COPYFILE_RECURSIVE);
    if (rc != 0) return errno == ENOENT ? respond_empty(c, r, 409, "Conflict") : respond_empty(c, r, 403, "Forbidden");
    return existed ? respond_empty(c, r, 204, "No Content") : respond_empty(c, r, 201, "Created");
}

static int do_lock(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    static unsigned long counter;
    char token[128];
    const char *open_ = strchr(r->if_header, '<'), *end = open_ ? strchr(open_, '>') : NULL;
    if (open_ && end && (size_t)(end - open_) < sizeof token) { /* a refresh keeps its token */
        snprintf(token, sizeof token, "%.*s", (int)(end - open_ - 1), open_ + 1);
    } else {
        snprintf(token, sizeof token, "opaquelocktoken:henge-%lx-%lx", (unsigned long)time(NULL), __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED));
    }
    int status = 200;
    char local[PATH_MAX];
    struct stat st;
    if (local_path(r->path, local, sizeof local) != 0) return respond_empty(c, r, 403, "Forbidden");
    if (stat(local, &st) != 0) { /* locking a name that isn't there makes an empty file */
        int fd = open(local, O_CREAT | O_WRONLY, 0644);
        if (fd < 0) return respond_empty(c, r, 409, "Conflict");
        close(fd);
        status = 201;
    }
    Text t = {0};
    addf(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
             "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope><D:depth>0</D:depth>"
             "<D:timeout>Second-3600</D:timeout><D:locktoken><D:href>%s</D:href></D:locktoken></D:activelock></D:lockdiscovery></D:prop>",
         token);
    char headers[256];
    snprintf(headers, sizeof headers, "Content-Type: application/xml; charset=utf-8\r\nLock-Token: <%s>\r\n", token);
    int rc = respond(c, r, status, status == 201 ? "Created" : "OK", headers, t.s, t.len);
    free(t.s);
    return rc;
}

/* ---- /.henge/ ---- */

/* What "curl -s http://10.0.2.4/.henge/install | sh" runs in macOS: Henge Helper, the menu bar app, in ~/Applications,
   started at login by a LaunchAgent (and again if it crashes, not when it is quit), in place of the first,
   clipboard-only helper. A Henge without the menu bar app gets that first helper. */
static const char install_script[] =
    "#!/bin/sh\n"
    "U=$(id -u)\n"
    "LA=\"$HOME/Library/LaunchAgents\"\n"
    "mkdir -p \"$LA\" \"$HOME/Applications\"\n"
    "T=$(mktemp -d) || exit 1\n"
    "trap 'rm -rf \"$T\"' 0\n"
    "if curl -fsS http://" HV_SHARE_ADDR "/.henge/helper -o \"$T/h.tgz\" 2>/dev/null && tar -xzf \"$T/h.tgz\" -C \"$T\"; then\n"
    "  A=\"$HOME/Applications/Henge Helper.app\"\n"
    "  P=\"$LA/com.henge.helper.plist\"\n"
    "  launchctl bootout \"gui/$U/com.henge.agent\" 2>/dev/null\n"
    "  rm -f \"$LA/com.henge.agent.plist\" \"$HOME/Library/Application Support/Henge/henge-agent\"\n"
    "  launchctl bootout \"gui/$U/com.henge.helper\" 2>/dev/null\n"
    "  rm -rf \"$A\" && mv \"$T/Henge Helper.app\" \"$A\" || { echo 'Could not install Henge Helper.'; exit 1; }\n"
    "  cat > \"$P\" <<EOF\n"
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>\n"
    "<key>Label</key><string>com.henge.helper</string>\n"
    "<key>ProgramArguments</key><array><string>$A/Contents/MacOS/Henge Helper</string></array>\n"
    "<key>RunAtLoad</key><true/>\n"
    "<key>KeepAlive</key><dict><key>SuccessfulExit</key><false/></dict>\n"
    "<key>LimitLoadToSessionType</key><string>Aqua</string>\n"
    "<key>ProcessType</key><string>Interactive</string>\n"
    "</dict></plist>\n"
    "EOF\n"
    "  launchctl bootstrap \"gui/$U\" \"$P\"\n"
    "  echo 'Henge Helper is in the menu bar. You can close this window.'\n"
    "  exit 0\n"
    "fi\n"
    "D=\"$HOME/Library/Application Support/Henge\"\n"
    "P=\"$LA/com.henge.agent.plist\"\n"
    "mkdir -p \"$D\"\n"
    "launchctl bootout \"gui/$U/com.henge.agent\" 2>/dev/null\n"
    "curl -fsS http://" HV_SHARE_ADDR "/.henge/agent | gunzip > \"$D/henge-agent\" || { echo 'Could not reach Henge.'; exit 1; }\n"
    "chmod 755 \"$D/henge-agent\"\n"
    "cat > \"$P\" <<EOF\n"
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>\n"
    "<key>Label</key><string>com.henge.agent</string>\n"
    "<key>ProgramArguments</key><array><string>$D/henge-agent</string></array>\n"
    "<key>RunAtLoad</key><true/><key>KeepAlive</key><true/>\n"
    "<key>LimitLoadToSessionType</key><string>Aqua</string>\n"
    "<key>ProcessType</key><string>Background</string>\n"
    "</dict></plist>\n"
    "EOF\n"
    "launchctl bootstrap \"gui/$U\" \"$P\"\n"
    "echo 'Henge is set up. You can close this window.'\n";

/* What "curl -s http://10.0.2.4/.henge/lighten | sh" runs in macOS: less background work and drawing, for a Mac
   whose CPUs are emulated: less animation and drawing, and the system part (update checks, Time Machine) with the
   Mac's password once. Apple's own background agents can't be turned off with System Integrity Protection on
   (launchctl disable of gui/ agents did not survive a log out on the Mac bench, 2026-11-08), so it doesn't try.
   Reduce Motion and Reduce Transparency: with SIP on, macOS refuses a script's write to com.apple.universalaccess
   ("Could not write domain"); with Henge's SIP setting off the user's own defaults write works and takes effect at
   the next login (lab 2026-12-11, Sequoia 24G90), so the script tries and says what is left to do by hand.
   For Dock, Launchpad and Quick Look, remember an absent key separately from an explicit Genie choice.
   Leave custom values alone. Keep the saved choice until undo succeeds or the user changes it by hand.
   Nothing reads the script's own stdin (sh is reading the script from it). */
static const char lighten_script[] =
    "#!/bin/sh\n"
    "echo 'Making macOS lighter for Henge...'\n"
    "ua=1\n" /* the ones it turns on are noted, so unlighten leaves ones set by hand alone */
    "for k in reduceMotion reduceTransparency; do\n"
    "  [ \"$(defaults read com.apple.universalaccess $k 2>/dev/null </dev/null)\" = 1 ] && continue\n"
    "  if defaults write com.apple.universalaccess $k -bool true 2>/dev/null </dev/null; then\n"
    "    defaults write co.hartl.henge.lighter $k -bool true </dev/null\n"
    "  else ua=0; fi\n"
    "done\n"
    "defaults write -g NSAutomaticWindowAnimationsEnabled -bool false </dev/null\n"
    "defaults write -g NSWindowResizeTime -float 0.001 </dev/null\n"
    "defaults write com.apple.dock launchanim -bool false </dev/null\n"
    "store=co.hartl.henge.lighter\n"
    "set_effect() {\n"
    "  defaults read \"$store\" \"$2\" >/dev/null 2>&1 </dev/null && return 0\n"
    "  if old=$(defaults read \"$1\" \"$2\" 2>/dev/null </dev/null); then\n"
    "    [ \"$2\" = mineffect ] && [ \"$old\" = genie ] || return 0\n"
    "  else\n"
    "    defaults read \"$1\" >/dev/null 2>&1 </dev/null || return 0\n"
    "    old=absent\n"
    "  fi\n"
    "  defaults write \"$store\" \"$2\" -string \"$old\" </dev/null || return 0\n"
    "  defaults write \"$1\" \"$2\" \"$3\" \"$4\" </dev/null || defaults delete \"$store\" \"$2\" </dev/null\n"
    "}\n"
    "set_effect com.apple.dock mineffect -string scale\n"
    "set_effect -g QLPanelAnimationDuration -float 0\n"
    "if test -d /System/Applications/Launchpad.app; then\n"
    "  set_effect com.apple.dock springboard-show-duration -float 0\n"
    "  set_effect com.apple.dock springboard-hide-duration -float 0\n"
    "fi\n"
    "defaults -currentHost write com.apple.screensaver idleTime -int 0 </dev/null\n"
    "defaults write com.apple.WindowManager StandardHideWidgets -int 1 </dev/null\n"
    "defaults write com.apple.WindowManager StageManagerHideWidgets -int 1 </dev/null\n"
    "W=\"/System/Library/Desktop Pictures/Solid Colors/Black.png\"\n"
    "[ -f \"$W\" ] || W=$(ls \"/System/Library/Desktop Pictures/Solid Colors/\"*.png 2>/dev/null | head -1)\n"
    "if [ -n \"$W\" ]; then\n"
    "  osascript -l JavaScript - \"$W\" >/dev/null 2>&1 <<'JS'\n"
    "ObjC.import('AppKit');\n"
    "function run(argv) {\n"
    "  var url = $.NSURL.fileURLWithPath(argv[0]), screens = $.NSScreen.screens;\n"
    "  for (var i = 0; i < screens.count; i++)\n"
    "    $.NSWorkspace.sharedWorkspace.setDesktopImageURLForScreenOptionsError(url, screens.objectAtIndex(i), $({}), null);\n"
    "}\n"
    "JS\n"
    "fi\n"
    "killall Dock 2>/dev/null\n"
    "echo 'Reduced window and Dock effects. Desktop widgets, the screen saver and moving wallpaper are off.'\n"
    "if [ $ua = 1 ]; then echo 'Reduce Motion and Reduce Transparency are on too.'\n"
    "else echo 'Also turn on Reduce Motion and Reduce Transparency: System Settings, Accessibility (Henge sets them itself only "
    "with its System Integrity Protection setting off).'; fi\n"
    "echo 'Log out and back in for all of it to take effect. To undo: curl -s http://" HV_SHARE_ADDR "/.henge/unlighten | sh'\n";

/* And back. The wallpaper stays as it is: pick one in System Settings. */
static const char unlighten_script[] =
    "#!/bin/sh\n"
    "for k in reduceMotion reduceTransparency; do\n" /* only what lighten turned on */
    "  [ \"$(defaults read co.hartl.henge.lighter $k 2>/dev/null </dev/null)\" = 1 ] || continue\n"
    "  defaults write com.apple.universalaccess $k -bool false 2>/dev/null </dev/null && "
    "defaults delete co.hartl.henge.lighter $k 2>/dev/null </dev/null\n"
    "done\n"
    "defaults delete -g NSAutomaticWindowAnimationsEnabled 2>/dev/null </dev/null\n"
    "defaults delete -g NSWindowResizeTime 2>/dev/null </dev/null\n"
    "defaults delete com.apple.dock launchanim 2>/dev/null </dev/null\n"
    "store=co.hartl.henge.lighter\n"
    "restore_effect() {\n"
    "  old=$(defaults read \"$store\" \"$2\" 2>/dev/null </dev/null) || return 0\n"
    "  if now=$(defaults read \"$1\" \"$2\" 2>/dev/null </dev/null); then\n"
    "    if [ \"$now\" = \"$3\" ]; then\n"
    "      case \"$2/$old\" in\n"
    "        mineffect/genie) defaults write \"$1\" \"$2\" -string genie </dev/null || return 0 ;;\n"
    "        */absent) defaults delete \"$1\" \"$2\" </dev/null || return 0 ;;\n"
    "        *) return 0 ;;\n"
    "      esac\n"
    "    fi\n"
    "  else\n"
    "    defaults read \"$1\" >/dev/null 2>&1 </dev/null || return 0\n"
    "  fi\n"
    "  defaults delete \"$store\" \"$2\" </dev/null\n"
    "}\n"
    "restore_effect com.apple.dock mineffect scale\n"
    "restore_effect -g QLPanelAnimationDuration 0\n"
    "restore_effect com.apple.dock springboard-show-duration 0\n"
    "restore_effect com.apple.dock springboard-hide-duration 0\n"
    "defaults -currentHost delete com.apple.screensaver idleTime 2>/dev/null </dev/null\n"
    "defaults write com.apple.WindowManager StandardHideWidgets -int 0 </dev/null\n"
    "defaults write com.apple.WindowManager StageManagerHideWidgets -int 0 </dev/null\n"
    "killall Dock 2>/dev/null\n"
    "echo 'Back as it was, apart from the wallpaper (System Settings, Wallpaper).'\n"
    "echo 'Log out and back in (or restart) for all of it to take effect.'\n";

static int serve_resource(Conn *c, Request *r, const char *path) {
    if (body_discard(c, r) != 0) return -1;
    int fd = path[0] ? open(path, O_RDONLY) : -1;
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        if (fd >= 0) close(fd);
        return respond_empty(c, r, 404, "Not Found");
    }
    char *data = malloc((size_t)st.st_size);
    ssize_t got = data ? pread(fd, data, (size_t)st.st_size, 0) : -1;
    close(fd);
    int rc = got == st.st_size ? respond(c, r, 200, "OK", "Content-Type: application/octet-stream\r\n", data, (size_t)got)
                               : respond_empty(c, r, 500, "Internal Server Error");
    free(data);
    return rc;
}

/* Called with clip_mu held, by any request from a helper. */
static void heard_from(const Request *r) {
    if (r->helper[0]) {
        helper_seen = time(NULL);
        snprintf(helper_seen_version, sizeof helper_seen_version, "%s", r->helper);
    } else {
        agent_seen = time(NULL);
    }
}

/* Wait with clip_mu held for a change, at most 25 s. A first poll (or a restored helper
   ahead of us) needs the current cursor immediately, without skipping the next 25 s of copies. */
static void wait_for_change(const Conn *c, const unsigned long *seq, unsigned long since) {
    struct timespec until;
    struct timeval now;
    gettimeofday(&now, NULL);
    until.tv_sec = now.tv_sec + 25;
    until.tv_nsec = now.tv_usec * 1000;
    while (c->session == share_session && *seq == since && pthread_cond_timedwait(&clip_cond, &clip_mu, &until) == 0) {}
}

static unsigned long since_of(const Request *r) {
    const char *q = strstr(r->query, "since=");
    return q ? strtoul(q + 6, NULL, 10) : 0;
}

/* GET ?since=N waits up to 25 s for a newer clipboard than N; with items=1 it is the list of items
   (HV_CLIP_ITEMS), else its text alone, for the first helper. */
static int clipboard_get(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    unsigned long since = since_of(r);
    int items = strstr(r->query, "items=1") != NULL;
    const char *ack = items && r->helper[0] ? strstr(r->query, "&applied=") : NULL;
    pthread_mutex_lock(&clip_mu);
    if (c->session != share_session) {
        pthread_mutex_unlock(&clip_mu);
        return -1;
    }
    heard_from(r);
    if (ack && paste_seq && since == paste_seq && paste_status == 0) {
        char *end;
        unsigned long applied = strtoul(ack + 9, &end, 10);
        if (end != ack + 9 && !*end) paste_status = applied == paste_seq ? 1 : -1;
    }
    wait_for_change(c, &device_seq, since);
    if (c->session != share_session) {
        pthread_mutex_unlock(&clip_mu);
        return -1;
    }
    heard_from(r);
    unsigned long seq = device_seq;
    char *body = NULL;
    size_t len = 0;
    // Even a freshly started helper can receive a pending, explicitly requested paste.
    if ((seq > since || (ack && paste_seq && !paste_status && seq != since)) && device_clip) {
        const char *data;
        if (items) {
            body = malloc(device_clip_len);
            if (body) memcpy(body, device_clip, device_clip_len), len = device_clip_len;
        } else if (hv_clip_find(device_clip, device_clip_len, "text", &data, &len)) {
            body = strndup(data, len);
        }
    }
    pthread_mutex_unlock(&clip_mu);
    char headers[128];
    snprintf(headers, sizeof headers, "X-Henge-Seq: %lu\r\n%s", seq, items ? "Content-Type: " HV_CLIP_ITEMS "\r\n" : "");
    int rc = body ? respond(c, r, 200, "OK", headers, body, len) : respond(c, r, 204, "No Content", headers, NULL, 0);
    free(body);
    return rc;
}

/* PUT: items (Content-Type HV_CLIP_ITEMS) or plain text. */
static int clipboard_put(Conn *c, Request *r) {
    size_t len = 0;
    char *body = body_small(c, r, &len);
    if (!body) return -1;
    char *items = NULL;
    size_t n = 0;
    if (!strncasecmp(r->content_type, HV_CLIP_ITEMS, strlen(HV_CLIP_ITEMS))) {
        if (!hv_clip_valid(body, len)) {
            free(body);
            return respond_empty(c, r, 400, "Bad Request");
        }
        items = body, n = len;
    } else {
        items = hv_clip_add(NULL, &n, "text", body, len);
        free(body);
    }
    pthread_mutex_lock(&clip_mu);
    if (c->session != share_session) {
        pthread_mutex_unlock(&clip_mu);
        free(items);
        return -1;
    }
    end_paste();
    free(guest_clip);
    guest_clip = items, guest_clip_len = n;
    heard_from(r);
    pthread_mutex_unlock(&clip_mu);
    return respond_empty(c, r, 204, "No Content");
}

/* GET ?since=N: the device's status (JSON) once it is newer than N, waiting up to 25 s. */
static int status_get(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    unsigned long since = since_of(r);
    pthread_mutex_lock(&clip_mu);
    if (c->session != share_session) {
        pthread_mutex_unlock(&clip_mu);
        return -1;
    }
    heard_from(r);
    const char *mem = r->helper[0] ? strstr(r->query, "&memory=") : NULL;
    unsigned pressure, used;
    char extra;
    if (mem && sscanf(mem + 8, "%u,%u%c", &pressure, &used, &extra) == 2 &&
        (pressure == 1 || pressure == 2 || pressure == 4) && used < 1048576) {
        guest_pressure = pressure;
        guest_swap_mb = used;
        memory_sample_ns = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    }
    wait_for_change(c, &status_seq, since);
    if (c->session != share_session) {
        pthread_mutex_unlock(&clip_mu);
        return -1;
    }
    heard_from(r);
    unsigned long seq = status_seq;
    char *json = seq != since && status_json ? strdup(status_json) : NULL;
    pthread_mutex_unlock(&clip_mu);
    char headers[96];
    snprintf(headers, sizeof headers, "X-Henge-Seq: %lu\r\nContent-Type: application/json\r\n", seq);
    int rc = json ? respond(c, r, 200, "OK", headers, json, strlen(json)) : respond(c, r, 204, "No Content", headers, NULL, 0);
    free(json);
    return rc;
}

/* POST: the helper asks for something the device does (HV_SHARE_*); the latest of two opposites wins. */
static int request_post(Conn *c, Request *r, unsigned what) {
    if (body_discard(c, r) != 0) return -1;
    if (!what) return respond_empty(c, r, 400, "Bad Request");
    static const unsigned pairs[][2] = {{HV_SHARE_SHOW_CONTROLS, HV_SHARE_HIDE_CONTROLS}, {HV_SHARE_AUTOHIDE_ON, HV_SHARE_AUTOHIDE_OFF}};
    pthread_mutex_lock(&clip_mu);
    if (c->session != share_session) {
        pthread_mutex_unlock(&clip_mu);
        return -1;
    }
    for (int k = 0; k < 2; k++) {
        if (what & pairs[k][0]) requests &= ~pairs[k][1];
        if (what & pairs[k][1]) requests &= ~pairs[k][0];
    }
    requests |= what;
    heard_from(r);
    pthread_mutex_unlock(&clip_mu);
    return respond_empty(c, r, 204, "No Content");
}

/* A delayed status poll (or a restored helper) must never put a newly active Mac to sleep. */
static int sleep_post(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    uint64_t ticket;
    char result[16], extra;
    if (!r->helper[0] || sscanf(r->query, "id=%llu&result=%15[a-z]%c", &ticket, result, &extra) != 2 || !ticket)
        return respond_empty(c, r, 400, "Bad Request");
    int answer = !strcmp(result, "clear") ? HV_SLEEP_CLEAR : !strcmp(result, "system") ? HV_SLEEP_SYSTEM
               : !strcmp(result, "display") ? HV_SLEEP_DISPLAY : !strcmp(result, "unknown") ? HV_SLEEP_UNKNOWN : 0;
    if (!answer) return respond_empty(c, r, 400, "Bad Request");
    pthread_mutex_lock(&clip_mu);
    int valid = c->session == share_session && clock_gettime_nsec_np(CLOCK_MONOTONIC) < sleep_deadline &&
                atomic_compare_exchange_strong(&sleep_ticket, &ticket, 0);
    if (valid) sleep_answer = answer;
    int sleep = valid && sleep_allowed && answer == HV_SLEEP_CLEAR;
    pthread_mutex_unlock(&clip_mu);
    if (!valid) return respond_empty(c, r, 409, "Conflict");
    return sleep ? respond_empty(c, r, 200, "OK") : respond_empty(c, r, 204, "No Content");
}

static int serve_henge(Conn *c, Request *r) {
    const char *what = r->path + strlen("/.henge/");
    if (!strcmp(what, "install") && !strcmp(r->method, "GET")) {
        if (body_discard(c, r) != 0) return -1;
        return respond(c, r, 200, "OK", "Content-Type: text/plain\r\n", install_script, sizeof install_script - 1);
    }
    if ((!strcmp(what, "lighten") || !strcmp(what, "unlighten")) && !strcmp(r->method, "GET")) {
        if (body_discard(c, r) != 0) return -1;
        const char *s = what[0] == 'l' ? lighten_script : unlighten_script;
        return respond(c, r, 200, "OK", "Content-Type: text/plain\r\n", s, strlen(s));
    }
    if (!strcmp(what, "agent") && !strcmp(r->method, "GET")) return serve_resource(c, r, agent_path);
    if (!strcmp(what, "helper") && !strcmp(r->method, "GET")) return serve_resource(c, r, helper_path);
    if (!strcmp(what, "helper-version") && !strcmp(r->method, "GET")) {
        if (body_discard(c, r) != 0) return -1;
        if (!helper_version[0]) return respond_empty(c, r, 404, "Not Found");
        return respond(c, r, 200, "OK", "Content-Type: text/plain\r\n", helper_version, strlen(helper_version));
    }
    if (!strcmp(what, "preview") && !strcmp(r->method, "POST")) {
        if (!r->helper[0] || r->query[0] || r->chunked || r->length <= 0 || r->length > HV_PREVIEW_BODY) {
            r->close = 1;
            return respond_empty(c, r, 400, "Bad Request");
        }
        size_t length;
        char *body = body_small(c, r, &length);
        if (!body) return -1;
        char *reply = malloc(HV_PREVIEW_REPLY);
        int status = reply ? hv_preview_handle(root, extra_folder, body, length, reply, HV_PREVIEW_REPLY) : 503;
        free(body);
        if (status == 200) {
            int rc = respond(c, r, 200, "OK", "Content-Type: application/json\r\n", reply, strlen(reply));
            free(reply);
            return rc;
        }
        free(reply);
        if (status == 204) return respond_empty(c, r, 204, "No Content");
        fprintf(stderr, "henge: preview unavailable (%d)\n", status);
        return respond_empty(c, r, status, "Preview unavailable");
    }
    if (!strcmp(what, "status") && !strcmp(r->method, "GET")) return status_get(c, r);
    if (!strcmp(what, "sleep") && !strcmp(r->method, "POST")) return sleep_post(c, r);
    if (!strcmp(what, "pause") && (!strcmp(r->method, "POST") || !strcmp(r->method, "PUT"))) return request_post(c, r, HV_SHARE_PAUSE);
    if (!strcmp(what, "controls") && (!strcmp(r->method, "POST") || !strcmp(r->method, "PUT"))) { /* ?do=show|hide|autohide-on|autohide-off */
        const char *d = strstr(r->query, "do=");
        d = d ? d + 3 : "";
        unsigned bit = !strncmp(d, "show", 4) ? HV_SHARE_SHOW_CONTROLS : !strncmp(d, "hide", 4) ? HV_SHARE_HIDE_CONTROLS
                     : !strncmp(d, "autohide-on", 11) ? HV_SHARE_AUTOHIDE_ON : !strncmp(d, "autohide-off", 12) ? HV_SHARE_AUTOHIDE_OFF : 0;
        return request_post(c, r, bit);
    }
    if (!strcmp(what, "audio-routing") && !strcmp(r->method, "GET")) return serve_resource(c, r, audio_tool_path);
    if (!strcmp(what, "clipboard") && !strcmp(r->method, "GET")) return clipboard_get(c, r);
    if (!strcmp(what, "clipboard") && !strcmp(r->method, "PUT")) return clipboard_put(c, r);
    if (body_discard(c, r) != 0) return -1;
    return respond_empty(c, r, 404, "Not Found");
}

/* ---- requests ---- */

static int header_is(const char *line, const char *name, const char **value) {
    size_t n = strlen(name);
    if (strncasecmp(line, name, n) != 0 || line[n] != ':') return 0;
    const char *v = line + n + 1;
    while (*v == ' ' || *v == '\t') v++;
    *value = v;
    return 1;
}

/* 1 with a request, 0 when the client is done, -1 on a malformed one. */
static int read_request(Conn *c, Request *r) {
    static __thread char head[HEAD_MAX];
    size_t n = 0;
    for (;;) {
        char ch;
        ssize_t got = conn_read(c, &ch, 1);
        if (got <= 0) return n ? -1 : 0;
        if (n + 1 >= sizeof head) return -1;
        head[n++] = ch;
        if (n >= 4 && !memcmp(head + n - 4, "\r\n\r\n", 4)) break;
        if (n == 2 && !memcmp(head, "\r\n", 2)) n = 0; /* blank lines between requests */
    }
    head[n] = 0;
    memset(r, 0, sizeof *r);
    r->range_from = r->range_to = -1;
    r->overwrite = 1;
    r->depth = 1;
    char *line = head, *eol = strstr(line, "\r\n");
    *eol = 0;
    char version[16];
    if (sscanf(line, "%15s %32767s %15s", r->method, r->target, version) != 3) return -1;
    char *query = strchr(r->target, '?');
    if (query) {
        *query++ = 0;
        snprintf(r->query, sizeof r->query, "%s", query);
    }
    /* A client may send the whole URL. */
    if (!strncasecmp(r->target, "http://", 7)) {
        char *p = strchr(r->target + 7, '/');
        memmove(r->target, p ? p : "/", strlen(p ? p : "/") + 1);
    }
    if (decode_path(r->target, r->path, sizeof r->path) != 0) return -1;
    if (!strcmp(version, "HTTP/1.0")) r->close = 1;
    for (line = eol + 2; *line; line = eol + 2) {
        eol = strstr(line, "\r\n");
        if (!eol) break;
        *eol = 0;
        const char *v;
        if (header_is(line, "Content-Length", &v)) r->length = strtoll(v, NULL, 10);
        else if (header_is(line, "Transfer-Encoding", &v)) r->chunked = strcasestr(v, "chunked") != NULL;
        else if (header_is(line, "Expect", &v)) r->expect_continue = strcasestr(v, "100-continue") != NULL;
        else if (header_is(line, "Connection", &v)) r->close = strcasestr(v, "close") != NULL || r->close;
        else if (header_is(line, "Depth", &v)) r->depth = v[0] == '0' ? 0 : 1;
        else if (header_is(line, "Overwrite", &v)) r->overwrite = v[0] != 'F' && v[0] != 'f';
        else if (header_is(line, "If", &v)) snprintf(r->if_header, sizeof r->if_header, "%s", v);
        else if (header_is(line, "Content-Type", &v)) snprintf(r->content_type, sizeof r->content_type, "%s", v);
        else if (header_is(line, "X-Henge-Helper", &v)) snprintf(r->helper, sizeof r->helper, "%s", v);
        else if (header_is(line, "Destination", &v)) {
            const char *p = v;
            if (!strncasecmp(p, "http://", 7) || !strncasecmp(p, "https://", 8)) {
                p = strchr(strstr(p, "//") + 2, '/');
                if (!p) p = "/";
            }
            if (decode_path(p, r->destination, sizeof r->destination) != 0) r->destination[0] = 0;
        } else if (header_is(line, "Range", &v) && !strncasecmp(v, "bytes=", 6)) {
            long long a = -1, b = -1;
            const char *s = v + 6;
            if (*s == '-') b = strtoll(s + 1, NULL, 10);
            else {
                char *end;
                a = strtoll(s, &end, 10);
                if (*end == '-' && end[1]) b = strtoll(end + 1, NULL, 10);
            }
            r->range_from = a, r->range_to = b;
        }
    }
    return 1;
}

static int handle(Conn *c, Request *r) {
    const char *m = r->method;
    if (photo_path(r->path) || photo_path(r->destination)) {
        if (photo_path(r->path)) {
            if (!strcmp(m, "PROPFIND")) return do_propfind(c, r);
            if (!strcmp(m, "GET") || !strcmp(m, "HEAD")) return do_get(c, r);
        }
        if (body_discard(c, r) != 0) return -1;
        int options = !strcmp(m, "OPTIONS");
        return respond(c, r, options ? 200 : 405, options ? "OK" : "Method Not Allowed",
                       "DAV: 1\r\nMS-Author-Via: DAV\r\nAllow: OPTIONS, GET, HEAD, PROPFIND\r\n", NULL, 0);
    }
    if (!strncmp(r->path, "/.henge/", 8)) return serve_henge(c, r);
    if (!strcmp(m, "OPTIONS")) {
        if (body_discard(c, r) != 0) return -1;
        return respond(c, r, 200, "OK",
                       "DAV: 1, 2\r\nMS-Author-Via: DAV\r\nAllow: OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, PROPFIND, PROPPATCH, MOVE, COPY, LOCK, UNLOCK\r\n", NULL, 0);
    }
    if (!strcmp(m, "PROPFIND")) return do_propfind(c, r);
    if (!strcmp(m, "PROPPATCH")) return do_proppatch(c, r);
    if (!strcmp(m, "GET") || !strcmp(m, "HEAD")) return do_get(c, r);
    if (!strcmp(m, "PUT")) return do_put(c, r);
    if (!strcmp(m, "DELETE")) return do_delete(c, r);
    if (!strcmp(m, "MKCOL")) return do_mkcol(c, r);
    if (!strcmp(m, "MOVE")) return do_move_copy(c, r, 1);
    if (!strcmp(m, "COPY")) return do_move_copy(c, r, 0);
    if (!strcmp(m, "LOCK")) return do_lock(c, r);
    if (!strcmp(m, "UNLOCK")) {
        if (body_discard(c, r) != 0) return -1;
        return respond_empty(c, r, 204, "No Content");
    }
    if (body_discard(c, r) != 0) return -1;
    return respond_empty(c, r, 405, "Method Not Allowed");
}

static void *connection(void *arg) {
    Conn *c = arg;
    Request *r = malloc(sizeof *r);
    for (;;) {
        int got = read_request(c, r);
        if (got <= 0) {
            if (got < 0) {
                memset(r, 0, sizeof *r);
                strcpy(r->method, "GET");
                r->close = 1;
                respond_empty(c, r, 400, "Bad Request");
            }
            break;
        }
        if (getenv("HV_SHARE_LOG")) fprintf(stderr, "share: %s %s\n", r->method, r->path);
        if (handle(c, r) != 0 || r->close) break;
    }
    close(c->fd);
    free(r);
    free(c);
    return NULL;
}

static void *listener(void *arg) {
    int server = (int)(intptr_t)arg;
    for (;;) {
        int fd = accept(server, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            usleep(100000);
            continue;
        }
        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
        Conn *c = calloc(1, sizeof *c);
        if (!c) {
            close(fd);
            continue;
        }
        c->fd = fd;
        pthread_mutex_lock(&clip_mu);
        c->session = share_session;
        pthread_mutex_unlock(&clip_mu);
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &a, connection, c) != 0) {
            close(fd);
            free(c);
        }
        pthread_attr_destroy(&a);
    }
    return NULL;
}

int hv_share_start(const char *folder, const char *socket_path, const char *agent, const char *audio_tool,
                   HvPreviewFolder extra, HvShareFolderNames names) {
    static int started;
    if (started) return 0;
    if (!realpath(folder, root)) return -1;
    extra_folder = extra;
    folder_names = names;
    hv_preview_monitor();
    snprintf(agent_path, sizeof agent_path, "%s", agent ? agent : "");
    snprintf(audio_tool_path, sizeof audio_tool_path, "%s", audio_tool ? audio_tool : "");
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(socket_path) >= sizeof addr.sun_path) {
        fprintf(stderr, "hengevm: share: socket path too long: %s\n", socket_path);
        return -1;
    }
    strcpy(addr.sun_path, socket_path);
    unlink(socket_path);
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server < 0 || bind(server, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(server, 16) != 0) {
        fprintf(stderr, "hengevm: share: %s: %s\n", socket_path, strerror(errno));
        if (server >= 0) close(server);
        return -1;
    }
    chmod(socket_path, 0600);
    pthread_t t;
    pthread_create(&t, NULL, listener, (void *)(intptr_t)server);
    pthread_detach(t);
    started = 1;
    return 0;
}
