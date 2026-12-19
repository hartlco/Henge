#ifndef HENGEVM_VIRTIO_FS_H
#define HENGEVM_VIRTIO_FS_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "virtio.h"

/* virtio-fs (virtio type 26): the shared folder as a file system the Mac reads directly, instead of over the network.

   macOS 13 and later have the driver built in (AppleVirtIOFS in com.apple.driver.AppleVirtIO). It speaks FUSE over the
   queues, in Linux's layouts and numbering (the driver converts open flags, errors and xattr flags itself), and the
   folder is named by the tag in the device config. This is the server side: each request becomes plain file calls on
   the folder, with file data moving straight between the file and the guest's buffers. Nothing in it is private to
   Apple, so no host can refuse it. Two queues: 0 (high priority: forgets) and 1 (requests); both are served alike.

   Requests run on worker threads, as virtio-blk's do: the CPU thread takes them off the queues (notify) and publishes
   completions (hv_virtio_fs_poll, from the board's tick). */

#define HV_VFS_RING 128
#define HV_VFS_WORKERS 4
#define HV_VFS_TAG "com.apple.virtio-fs.automount"

typedef struct HvVfsReq {
    HvVirtqElem e;
    int q;
    uint32_t written;
    int done, pushed;
    uint64_t t_done;               /* when a worker finished it (HV_FS_LOG timing) */
} HvVfsReq;

struct HvVfsTable;

typedef struct HvVirtioFs {
    HvVirtio vio;
    HvVfsReq *ring;
    uint32_t submitted, published; /* CPU thread */
    uint32_t claimed;              /* workers, under mu */
    int inflight;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t worker[HV_VFS_WORKERS];
    int workers_started, stopping;
    struct HvVfsTable *t;          /* the folder, the nodes and handles the guest holds (its own lock) */
    int timing;                    /* HV_FS_LOG: where a request's time goes, every 1000 requests */
    uint64_t t_pushed, n_timed, sum_deliver, sum_turn;
} HvVirtioFs;

/* The folder the next machine shares this way (set beside the network share, hv_share_start); NULL: none. */
void hv_virtio_fs_set_folder(const char *folder);
const char *hv_virtio_fs_folder(void);

/* Another folder of the device's (an SD card, a drive, another app's folder), shown at the top of the shared folder as
   name. Added and taken away at any time, also while the Mac runs; a name already there is replaced. 0, or -errno. */
int hv_virtio_fs_add_folder(const char *name, const char *path);
/* An independent descriptor for a shared folder, or -errno (including -ENOENT). */
int hv_virtio_fs_dup_folder(const char *name);
/* Snapshot of the added names, NUL-separated with an empty name at the end. Caller frees it. */
char *hv_virtio_fs_folder_names(void);
void hv_virtio_fs_remove_folder(const char *name);

/* NULL if the folder can't be opened. tag: what the guest knows it by (HV_VFS_TAG: macOS mounts it by itself). */
HvVirtioFs *hv_virtio_fs_create(HvMachine *m, struct HvPcie *bus, const char *folder, const char *tag, int linux_guest);
/* CPU 0 with the device lock: publish finished requests and raise the interrupt. */
void hv_virtio_fs_poll(HvVirtioFs *f);
/* After the CPUs stop: let requests in flight finish and join the workers; start them again after. */
void hv_virtio_fs_stop(HvVirtioFs *f);
int hv_virtio_fs_start(HvVirtioFs *f);
/* Stopped and every request handed back. */
int hv_virtio_fs_idle(HvVirtioFs *f);
/* 1 while the guest has this file open, 0 once closed, -1 if unavailable.
   The caller keeps the machine alive for the duration of this call. */
int hv_virtio_fs_file_open(HvVirtioFs *f, uint64_t dev, uint64_t ino);
void hv_virtio_fs_destroy(HvVirtioFs *f);

/* Saving the machine: the nodes and handles the guest holds, as bytes (buf NULL: the size needed). Loading puts them
   back; files are opened again by name when the guest next uses them. 0, or -1 if the bytes don't make sense. */
size_t hv_virtio_fs_state(HvVirtioFs *f, uint8_t *buf, size_t n);
int hv_virtio_fs_set_state(HvVirtioFs *f, const uint8_t *buf, size_t n);

#endif
