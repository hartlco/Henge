#ifndef HENGEVM_VIRTIO_VT_H
#define HENGEVM_VIRTIO_VT_H

#include <pthread.h>
#include <stdint.h>

#include "virtio.h"

/* Apple's paravirtual VideoToolbox device (PCI 0x106b:0x1a03), the one Apple's own Mac virtual machines give their
   guests for hardware video codecs. The guest's AppleVideoToolboxParavirtualization driver is a message pipe
   between the guest's VideoToolbox and the host's. Where the OS refuses paravirtual decoding, Henge can answer
   decoder messages itself while forwarding encoder sessions to the OS.

   Two queues, no device config. Queue 0, guest to host: a readable message and a writable status word. A message
   may start with a 0x30-byte 'subs' box {u32 big-endian size, 'subs', 5 big-endian u64 surface mapping ids}: the
   guest IOSurfaces it uses, named by the graphics device's IOSurface mapper (pvg_lite). Each goes to the host
   session as an IOSurface over the guest's own pages, so the host's decoder writes frames straight into them.
   The status (the session's OSStatus) goes in the first 4 bytes of the writable part. Queue 1, host to guest: the
   guest posts writable buffers and gets one message in each. (Read from Virtualization.framework's device, the
   macOS 27 host's com.apple.Virtualization.VirtualMachine.) */

#define HV_VVT_JOBS 64     /* guest messages handed to the host session and not yet answered */
#define HV_VVT_PENDING 1024 /* host messages waiting for a guest buffer */

struct HvPvgLite;
struct HvPcie;

typedef struct HvVvtJob {
    HvVirtqElem e;
    uint32_t gen;
    int32_t status;
    int done, pushed;
} HvVvtJob;

typedef struct HvVirtioVt {
    HvVirtio vio;
    HvMachine *m;
    struct HvPvgLite *pvg;
    void *queue;            /* dispatch_queue_t: the host session's calls, one at a time, in order */
    void *session;          /* VTParavirtualizationHostSessionRef */
    void *own;              /* VtHost: Henge answers decoder messages itself (devices/vt_host.c) */
    struct VtEncoders *encoders; /* mixed mode: hosts and session UUIDs for the Apple encoder path */
    void *direct;           /* direct hardware compression sessions on Henge's video queue */
    uint32_t session_gen;   /* the current queue-side sessions belong to these rings */
    void (^close_session)(void); /* cuts off callbacks, then invalidates the Apple session */
    void *surfaces;         /* CFMutableDictionaryRef: mapping id -> IOSurface over guest pages (queue only) */
    HvVvtJob *jobs;
    uint32_t submitted, published;
    _Atomic uint32_t gen;   /* bumps when the guest resets the device: older answers are dropped */
    pthread_mutex_t mu;     /* pending */
    void *pending[HV_VVT_PENDING];
    uint32_t pending_head, pending_tail;
    HvVirtqElem rx;
    int log;
    /* Counters for the log line. */
    _Atomic uint64_t to_host, to_host_bytes, to_guest, to_guest_bytes, errors, wraps, wrap_fails, dropped;
    uint64_t last_line_ns, last_to_host, last_to_guest;
} HvVirtioVt;

/* NULL if this host has no VideoToolbox host session (the Mac then has no such device, as before). */
HvVirtioVt *hv_virtio_vt_create(HvMachine *m, struct HvPcie *bus, struct HvPvgLite *pvg);
/* CPU 0 with the device lock: answers that came back, messages for the guest. */
void hv_virtio_vt_poll(HvVirtioVt *d);
/* The machine is stopped (to be saved): every message the guest sent is answered. */
void hv_virtio_vt_quiesce(HvVirtioVt *d);
/* A saved Mac was loaded: a new host session, and the guest is told its sessions are gone (as Apple's host does). */
void hv_virtio_vt_restored(HvVirtioVt *d);
void hv_virtio_vt_destroy(HvVirtioVt *d);

#endif
