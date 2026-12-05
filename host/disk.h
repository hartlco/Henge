#ifndef HENGEVM_DISK_H
#define HENGEVM_DISK_H

#include <stdint.h>
#include <sys/uio.h>

/* A raw disk image file, optionally starting `offset` bytes in (QEMU's vmapple
   notes say the first 16 KB of auxiliary.bin is metadata the guest never sees). */
typedef struct HvDisk {
    int fd;
    int wfd;         /* writes, past the host's cache (F_NOCACHE); -1: through fd */
    int rfd;         /* reads, past the host's cache (F_NOCACHE); -1: through fd */
    uint64_t offset;
    uint64_t size;   /* bytes visible to the guest */
    int readonly;
    int no_punch;    /* the file system cannot deallocate ranges: discards are ignored */
    uint64_t discarded; /* bytes given back to the host's file system */
} HvDisk;

/* Bytes the guest has read and written, all disks together, for the stats. */
extern uint64_t hv_disk_read_bytes, hv_disk_written_bytes;

int hv_disk_open(HvDisk *d, const char *path, uint64_t offset, int readonly);
void hv_disk_close(HvDisk *d);
/* Return 0, or -1 on an I/O error or an access past the end. */
int hv_disk_read(HvDisk *d, uint64_t off, void *buf, uint64_t len);
/* Vector operations return bytes transferred, zero for scalar fallback, or -1 on error. */
ssize_t hv_disk_readv(HvDisk *d, uint64_t off, const struct iovec *buffers, int count);
ssize_t hv_disk_writev(HvDisk *d, uint64_t off, const struct iovec *buffers, int count);
int hv_disk_write(HvDisk *d, uint64_t off, const void *buf, uint64_t len);
int hv_disk_flush(HvDisk *d);
/* The guest no longer needs these bytes (a TRIM): the whole host blocks inside them are deallocated from the file, so
   the space goes back to the host and they read as zeros; the partial blocks at either end keep what they held. 0, or
   -1 for a range past the end or a read-only disk. A file system that cannot deallocate is not an error. */
int hv_disk_discard(HvDisk *d, uint64_t off, uint64_t len);

#endif
