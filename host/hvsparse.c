#include "hvsparse.h"

#include <compression.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define CHUNK (8u << 20)

/* The offset of a zero-length record is unused. Older readers stop at
   that record and older writers set it to zero. Hash in the same pass
   that moves the disk so there is no second read of a multi-GB image. */
static uint64_t integrity_tag(uint32_t crc) {
    return UINT64_C(0x3143524300000000) | crc;
}

static uint32_t record_crc(uint32_t crc, const uint64_t rec[2], const uint8_t *buf) {
    crc = (uint32_t)crc32(crc, (const Bytef *)rec, 16);
    return (uint32_t)crc32(crc, buf, (uInt)rec[1]);
}

static int write_all(int fd, const void *p, size_t n) {
    const uint8_t *b = p;
    while (n) {
        ssize_t w = write(fd, b, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        b += w, n -= (size_t)w;
    }
    return 0;
}

typedef struct {
    int fd;
    compression_stream stream;
    compression_status status;
    uint8_t *input;
    uint64_t remaining;
} Reader;

/* Only the app's first-boot seed is compressed. Keep the existing disk
   format and validation, without writing a second GB-sized staging file. */
static int decode(Reader *r, void *p, size_t n) {
    compression_stream *s = &r->stream;
    s->dst_ptr = p;
    s->dst_size = n;
    while (s->dst_size && r->status == COMPRESSION_STATUS_OK) {
        if (!s->src_size && r->remaining) {
            size_t want = r->remaining < CHUNK ? (size_t)r->remaining : CHUNK;
            ssize_t got = read(r->fd, r->input, want);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return -1;
            s->src_ptr = r->input;
            s->src_size = (size_t)got;
            r->remaining -= (uint64_t)got;
        }
        size_t in = s->src_size, out = s->dst_size;
        r->status = compression_stream_process(s, r->remaining ? 0 : COMPRESSION_STREAM_FINALIZE);
        if (r->status == COMPRESSION_STATUS_ERROR ||
            (r->status == COMPRESSION_STATUS_OK && in == s->src_size && out == s->dst_size)) return -1;
    }
    return 0;
}

static int read_all(Reader *reader, void *p, size_t n) {
    if (reader->input) return decode(reader, p, n) || reader->stream.dst_size ? -1 : 0;
    uint8_t *b = p;
    while (n) {
        ssize_t r = read(reader->fd, b, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        b += r, n -= (size_t)r;
    }
    return 0;
}

static int all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i]) return 0;
    return 1;
}

/* Packing and unpacking stream tens of gigabytes once, so they skip the host's cache (F_NOCACHE): on an iPad,
   copying a Mac through iPadOS's cache would ask it for a fresh page per 16 KB and push out what other apps (and
   Henge) keep in memory, as a macOS install did. Lab Mac SSD, 1.5 GB of data: packing ~1 s either way, unpacking
   1.8 s against 1.1-1.25 s cached. HV_SPARSE_CACHE=1 copies through the cache. Where the file system refuses
   F_NOCACHE the cache is used. */
static int uncached(int fd) {
    const char *c = getenv("HV_SPARSE_CACHE");
    if (fd >= 0 && !(c && atoi(c))) (void)fcntl(fd, F_NOCACHE, 1);
    return fd;
}

/* Neither a short transfer nor an unreadable source should truncate an
   earlier backup. Keep the new file beside its destination until synced. */
static int open_output(const char *path, const struct stat *input, char tmp[PATH_MAX], int installing) {
    struct stat output;
    if (lstat(path, &output) == 0) {
        if (!S_ISREG(output.st_mode) || (output.st_dev == input->st_dev && output.st_ino == input->st_ino)) return -1;
    } else if (errno != ENOENT) return -1;
    if (snprintf(tmp, PATH_MAX, "%s.%sXXXXXX", path, installing ? "install-" : "") >= PATH_MAX) return -1;
    return uncached(mkstemp(tmp));
}

static int finish(int in, const struct stat *start, int out, const char *tmp, const char *path, int rc, int exclusive) {
    struct stat end;
    if (!rc && (fstat(in, &end) || start->st_size != end.st_size ||
                start->st_mtimespec.tv_sec != end.st_mtimespec.tv_sec ||
                start->st_mtimespec.tv_nsec != end.st_mtimespec.tv_nsec)) rc = -1;
    if (in >= 0) close(in);
    if (out < 0) return -1;
    if (!rc) {
        do rc = fsync(out); while (rc && errno == EINTR);
    }
    if (close(out)) rc = -1;
    if (!rc && (exclusive ? renamex_np(tmp, path, RENAME_EXCL) : rename(tmp, path)) == 0) return 0;
    unlink(tmp);
    return -1;
}

static off_t seek_run(int fd, off_t pos, int whence) {
    off_t found;
    do found = lseek(fd, pos, whence); while (found < 0 && errno == EINTR);
    return found;
}

static int unsupported(void) {
    return errno == EINVAL || errno == ENOTSUP || errno == ENOSYS;
}

/* One UI update per percentage point, even on a highly fragmented disk. */
static void report(void (*progress)(uint64_t, uint64_t, void *), void *opaque,
                   uint64_t done, uint64_t size, int *last) {
    if (!progress || !size) return;
    int percent = (int)((__uint128_t)done * 100 / size);
    if (percent > *last) {
        *last = percent;
        progress(done, size, opaque);
    }
}

int hv_sparse_pack_progress(const char *src, const char *dst, void (*progress)(uint64_t, uint64_t, void *), void *opaque) {
    int in = uncached(open(src, O_RDONLY)), out = -1;
    struct stat st;
    uint8_t *buf = malloc(CHUNK);
    int rc = -1;
    char tmp[PATH_MAX];
    if (in < 0 || fstat(in, &st) != 0 || !S_ISREG(st.st_mode) || !buf) goto done;
    out = open_output(dst, &st, tmp, 0);
    if (out < 0) goto done;
    uint64_t size = (uint64_t)st.st_size;
    if (write_all(out, "HVSPARSE", 8) || write_all(out, &size, 8)) goto done;
    uint32_t crc = (uint32_t)crc32(0, (const Bytef *)&size, sizeof size);
    /* Walk the data runs (SEEK_DATA/SEEK_HOLE), and skip zero chunks inside them too. */
    off_t pos = 0;
    int last = -1;
    while ((uint64_t)pos < size) {
        off_t data = seek_run(in, pos, SEEK_DATA);
        if (data < 0 && errno == ENXIO) break; /* only ENXIO means no more data */
        int linear = data < 0 && unsupported();
        if (linear) data = pos; /* read through holes */
        if (data < pos || data > st.st_size) goto done;
        if (data == st.st_size) break;
        off_t hole = linear ? st.st_size : seek_run(in, data, SEEK_HOLE);
        if (hole < 0 && (unsupported() || errno == ENXIO)) hole = st.st_size;
        if (hole <= data || hole > st.st_size) goto done;
        for (off_t at = data; at < hole;) {
            size_t n = (size_t)(hole - at < CHUNK ? hole - at : CHUNK);
            ssize_t got;
            do got = pread(in, buf, n, at); while (got < 0 && errno == EINTR);
            if (got != (ssize_t)n) goto done;
            if (!all_zero(buf, n)) {
                uint64_t rec[2] = {(uint64_t)at, n};
                crc = record_crc(crc, rec, buf);
                if (write_all(out, rec, 16) || write_all(out, buf, n)) goto done;
            }
            at += (off_t)n;
            report(progress, opaque, (uint64_t)at, size, &last);
        }
        pos = hole;
    }
    uint64_t end[2] = {integrity_tag(crc), 0};
    if (write_all(out, end, 16)) goto done;
    rc = 0;
done:
    free(buf);
    return finish(in, &st, out, tmp, dst, rc, 0);
}

int hv_sparse_pack(const char *src, const char *dst) { return hv_sparse_pack_progress(src, dst, NULL, NULL); }

static int unpack(const char *src, const char *dst, void (*progress)(uint64_t, uint64_t, void *), void *opaque,
                  uint64_t expected, int (^install_progress)(uint64_t, uint64_t)) {
    int in = uncached(open(src, O_RDONLY)), out = -1;
    struct stat st;
    uint8_t *buf = malloc(CHUNK);
    int rc = -1;
    char magic[8];
    uint64_t size;
    char tmp[PATH_MAX];
    Reader reader = {.fd = in};
    if (in < 0 || fstat(in, &st) != 0 || !S_ISREG(st.st_mode) || !buf) goto done;
    if (expected) {
        struct stat existing;
        if (!lstat(dst, &existing) || errno != ENOENT) goto done;
        if (compression_stream_init(&reader.stream, COMPRESSION_STREAM_DECODE, COMPRESSION_LZMA) != COMPRESSION_STATUS_OK)
            goto done;
        reader.remaining = (uint64_t)st.st_size;
        reader.input = malloc(CHUNK);
        if (!reader.input) goto done;
    }
    if (read_all(&reader, magic, 8) || memcmp(magic, "HVSPARSE", 8) ||
        read_all(&reader, &size, 8) || size > INT64_MAX || (expected && size != expected)) goto done;
    out = open_output(dst, &st, tmp, !!expected);
    if (out < 0) goto done;
    if (ftruncate(out, (off_t)size) != 0) goto done; /* the holes stay holes */
    uint32_t crc = (uint32_t)crc32(0, (const Bytef *)&size, sizeof size);
    uint64_t previous = 0, consumed = 16;
    int last = -1;
    for (;;) {
        uint64_t rec[2];
        if (read_all(&reader, rec, 16)) goto done;
        if (!rec[1]) {
            if ((expected || rec[0]) && rec[0] != integrity_tag(crc)) goto done;
            break;
        }
        if (rec[1] > CHUNK || rec[0] < previous || rec[0] > size || rec[1] > size - rec[0]) goto done;
        if (read_all(&reader, buf, rec[1])) goto done;
        crc = record_crc(crc, rec, buf);
        ssize_t wrote;
        do wrote = pwrite(out, buf, rec[1], (off_t)rec[0]); while (wrote < 0 && errno == EINTR);
        if (wrote != (ssize_t)rec[1]) goto done;
        previous = rec[0] + rec[1];
        consumed += 16 + rec[1];
        report(progress, opaque, consumed, (uint64_t)st.st_size, &last);
        if (install_progress && install_progress((uint64_t)st.st_size - reader.remaining - reader.stream.src_size,
                                                  (uint64_t)st.st_size)) goto done;
    }
    /* A spurious zero-length record in the middle must not turn a
       partially unpacked disk into a successful import. */
    if (expected) {
        uint8_t extra;
        if (decode(&reader, &extra, 1) || reader.status != COMPRESSION_STATUS_END ||
            !reader.stream.dst_size || reader.remaining || reader.stream.src_size) goto done;
    }
    if (seek_run(in, 0, SEEK_CUR) == st.st_size) rc = 0;
done:
    if (reader.stream.state) compression_stream_destroy(&reader.stream);
    free(reader.input);
    free(buf);
    return finish(in, &st, out, tmp, dst, rc, !!expected);
}

int hv_sparse_unpack(const char *src, const char *dst, void (*progress)(uint64_t, uint64_t, void *), void *opaque) {
    return unpack(src, dst, progress, opaque, 0, NULL);
}

int hv_sparse_install_xz(const char *src, const char *dst, uint64_t expected_size,
                         int (^progress)(uint64_t, uint64_t)) {
    if (!expected_size) return -1;
    return unpack(src, dst, NULL, NULL, expected_size, progress);
}
