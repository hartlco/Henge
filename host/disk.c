#include <fcntl.h>
#include <errno.h>
#include "../core/machine.h"
#include "disk.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <unistd.h>

#define DISK_IO_CHUNK (128u << 20)

uint64_t hv_disk_read_bytes, hv_disk_written_bytes;
#define COUNT(c, n) __atomic_fetch_add(&(c), (uint64_t)(n), __ATOMIC_RELAXED)

int hv_disk_open(HvDisk *d, const char *path, uint64_t offset, int readonly) {
    d->wfd = d->rfd = -1;
    d->no_punch = 0;
    d->discarded = 0;
    d->fd = open(path, readonly ? O_RDONLY : O_RDWR);
    if (d->fd < 0) return -1;
    struct stat st;
    if (fstat(d->fd, &st) != 0 || (uint64_t)st.st_size < offset) {
        close(d->fd);
        d->fd = -1;
        return -1;
    }
    d->offset = offset;
    d->size = (uint64_t)st.st_size - offset;
    d->readonly = readonly;
    /* HV_WRITE_CACHE=0: writes skip the host's cache (F_NOCACHE), so a long run of them cannot pile up
       gigabytes of dirty pages; reads stay cached, and the kernel keeps the two coherent. Off by default here:
       on the Mac bench big writes took 2-3x as long that way (2 GB + sync 4-6 s -> 9-17 s) and everyday
       work was no faster. The phone's installer turns it on for the restore, which writes ~15 GB at once, and
       the iPad app for every Mac (ios/Henge/EngineTuning.swift): an unarchive there ran iPadOS out of memory. */
    const char *wc = getenv("HV_WRITE_CACHE");
    if (!readonly && wc && !atoi(wc)) {
        d->wfd = open(path, O_RDWR);
        if (d->wfd >= 0 && fcntl(d->wfd, F_NOCACHE, 1) == -1) {
            close(d->wfd);
            d->wfd = -1;
        }
    }
    /* Reads skip the host's cache (F_NOCACHE); HV_READ_CACHE=1 reads through it as before. The guest keeps its own
       cache of what it reads, in its RAM, so the host's copy is a second one, and on an iPad iPadOS makes room for it
       partly by compressing the guest's RAM. On the lab Mac, cold and warm reads took as long either way, and the
       disk image's pages in the host's cache before a big write stayed at 0.4-0.8 GB (what the guest had written), against 0.9-1.5 GB. */
    const char *rc = getenv("HV_READ_CACHE");
    if (!rc || !atoi(rc)) {
        d->rfd = open(path, O_RDONLY);
        if (d->rfd >= 0 && fcntl(d->rfd, F_NOCACHE, 1) == -1) {
            close(d->rfd);
            d->rfd = -1;
        }
    }
    return 0;
}

void hv_disk_close(HvDisk *d) {
    if (d->fd >= 0) close(d->fd);
    if (d->wfd >= 0) close(d->wfd);
    if (d->rfd >= 0) close(d->rfd);
    d->fd = d->wfd = d->rfd = -1;
}

int hv_disk_read(HvDisk *d, uint64_t off, void *buf, uint64_t len) {
    if (off > d->size || len > d->size - off) return -1;
    uint8_t *p = buf;
    while (len) {
        size_t count = len > DISK_IO_CHUNK ? DISK_IO_CHUNK : (size_t)len;
        ssize_t n = pread(d->rfd >= 0 ? d->rfd : d->fd, p, count, (off_t)(d->offset + off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        COUNT(hv_disk_read_bytes, n);
        p += n;
        off += (uint64_t)n;
        len -= (uint64_t)n;
    }
    return 0;
}

static ssize_t disk_vector(HvDisk *d, uint64_t off, const struct iovec *buffers, int count, int write) {
    if (write && d->readonly) return -1;
    uint64_t bytes = 0;
    for (int i = 0; i < count; i++) {
        if (buffers[i].iov_len > DISK_IO_CHUNK - bytes) return 0;
        bytes += buffers[i].iov_len;
    }
    if (!bytes || off > d->size || bytes > d->size - off) return 0;
    ssize_t n;
    do {
        off_t pos = (off_t)(d->offset + off);
        n = write ? pwritev(d->wfd >= 0 ? d->wfd : d->fd, buffers, count, pos)
                  : preadv(d->rfd >= 0 ? d->rfd : d->fd, buffers, count, pos);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == ENOTSUP || errno == ENOSYS || errno == EINVAL)) return 0;
    if (n > 0) {
        if (write) COUNT(hv_disk_written_bytes, n);
        else COUNT(hv_disk_read_bytes, n);
    }
    return n > 0 ? n : -1;
}

ssize_t hv_disk_readv(HvDisk *d, uint64_t off, const struct iovec *buffers, int count) {
    return disk_vector(d, off, buffers, count, 0);
}

ssize_t hv_disk_writev(HvDisk *d, uint64_t off, const struct iovec *buffers, int count) {
    return disk_vector(d, off, buffers, count, 1);
}

int hv_disk_write(HvDisk *d, uint64_t off, const void *buf, uint64_t len) {
    if (d->readonly || off > d->size || len > d->size - off) return -1;
    const uint8_t *p = buf;
    while (len) {
        size_t count = len > DISK_IO_CHUNK ? DISK_IO_CHUNK : (size_t)len;
        ssize_t n = pwrite(d->wfd >= 0 ? d->wfd : d->fd, p, count, (off_t)(d->offset + off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        COUNT(hv_disk_written_bytes, n);
        p += n;
        off += (uint64_t)n;
        len -= (uint64_t)n;
    }
    return 0;
}

int hv_disk_discard(HvDisk *d, uint64_t off, uint64_t len) {
    if (d->readonly || off > d->size || len > d->size - off) return -1;
    if (d->no_punch || !len) return 0;
#ifdef F_PUNCHHOLE
    const uint64_t block = 4096; /* APFS on macOS and iOS; F_PUNCHHOLE wants whole blocks */
    uint64_t start = (d->offset + off + block - 1) / block * block, end = (d->offset + off + len) / block * block;
    if (end <= start) return 0;
    fpunchhole_t hole = {.fp_offset = (off_t)start, .fp_length = (off_t)(end - start)};
    int r;
    do r = fcntl(d->fd, F_PUNCHHOLE, &hole);
    while (r == -1 && errno == EINTR);
    if (r == 0) __atomic_fetch_add(&d->discarded, end - start, __ATOMIC_RELAXED);
    else if (errno == ENOTSUP || errno == EINVAL || errno == ENOTTY) d->no_punch = 1;
#else
    d->no_punch = 1;
#endif
    return 0;
}

/* HV_FLUSH: 0 fsync; 1 nothing here, what was written is safe in the host's cache as long as the
   host runs; 2 fcntl(F_BARRIERFSYNC). */
int hv_disk_flush(HvDisk *d) {
    if (d->readonly || hv_knob[HV_K_FLUSH] == 1) return 0;
    int rc;
    if (hv_knob[HV_K_FLUSH] == 2) {
        do rc = fcntl(d->fd, F_BARRIERFSYNC); while (rc < 0 && errno == EINTR);
        if (rc >= 0) return 0;
        if (errno != EINVAL && errno != ENOTSUP) return -1;
        /* A volume without barriers can still honor a full flush. */
    }
    do rc = fsync(d->fd); while (rc < 0 && errno == EINTR);
    return rc;
}
