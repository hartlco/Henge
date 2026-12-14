#ifndef HENGEVM_SCROLL_TRACE_H
#define HENGEVM_SCROLL_TRACE_H

#include <stdatomic.h>
#include <stdint.h>

/* Scroll trace (HV_SCROLL_TRACE=1, on by default on the iPad): for 2 s from a scroll input, when each frame went to the
   display and when it was on screen, with Henge's counters at each one. A frame shown more than 25 ms after the one
   before it while a scroll input waited is a stutter: the report says what Henge was doing in that gap.

   One full VM runs in the iOS process. The start time identifies its capture even
   if a drawable's callback arrives after a different VM has started. */
extern _Atomic uint64_t hv_scroll_trace_start_ns;
static inline uint64_t hv_scroll_trace_active(void) {
    return atomic_load_explicit(&hv_scroll_trace_start_ns, memory_order_relaxed);
}

/* GPU counters and existing non-idle guest CPU samples during a capture. */
enum { HV_ST_SWAPS, HV_ST_EXEC_NS, HV_ST_GPU_NS, HV_ST_COMPILES, HV_ST_COMPILE_NS,
       HV_ST_GUEST_COMPILER, HV_ST_WINDOWSERVER, HV_ST_GUEST_OTHER, HV_ST_N };
extern _Atomic uint64_t hv_scroll_trace_counts[HV_ST_N];
static inline void hv_scroll_trace_add(int k, uint64_t v) {
    if (hv_scroll_trace_active()) atomic_fetch_add_explicit(&hv_scroll_trace_counts[k], v, memory_order_relaxed);
}

struct HvMachine;
/* At each VM's start: on from HV_SCROLL_TRACE=1; the machine whose code cache and CPUs the report reads. */
void hv_scroll_trace_setup(struct HvMachine *m);
/* Number of recent on-screen captures with a long input wait and process memory read-back.
   The outputs describe the longest of them. Offscreen renderers supply diagnostics only. */
unsigned hv_scroll_trace_memory(uint32_t *wait_ms, uint32_t *swap_mb, uint32_t *decompressed_mb);
/* A trackpad sample. Wheel steps have their own route through virtio. */
void hv_scroll_trace_input(void);
typedef struct {
    uint64_t capture;
    unsigned slot;
} HvWheelTicket;
typedef enum {
    HV_WHEEL_QUEUED, HV_WHEEL_DISPATCHED, HV_WHEEL_EXPIRED, HV_WHEEL_STOPPED,
    HV_WHEEL_DUPLICATE, HV_WHEEL_FULL, HV_WHEEL_BUFFERED, HV_WHEEL_EVICTED,
    HV_WHEEL_BAD_BUFFER, HV_WHEEL_DELIVERED, HV_WHEEL_UNAVAILABLE, HV_WHEEL_STATES
} HvWheelState;
HvWheelTicket hv_scroll_trace_wheel(void);
void hv_scroll_trace_dispatch(HvWheelTicket ticket, HvWheelState state);
/* Under the mouse lock. End is the ring position just after this report's SYN. */
void hv_scroll_trace_submit(HvWheelTicket ticket, HvWheelState state, unsigned suppressed, uint32_t end, unsigned count);
void hv_scroll_trace_retire(uint32_t after, HvWheelState state);
/* Guest swap submission, before queuing work for the GPU. Carry this time
   with the actual texture through presenter retries and frame replacement. */
uint64_t hv_scroll_trace_scanout(void);
void hv_scroll_trace_begin(void);
/* Flush a short capture when the VM is torn down before its deadline. */
void hv_scroll_trace_finish(void);
void hv_scroll_trace_cancel(void);
uint64_t hv_scroll_trace_now(void);
void hv_scroll_trace_range(uint64_t capture, uint64_t since);
void hv_scroll_trace_batch(uint64_t capture, uint64_t first_fallback);
/* A frame going to the display (wait_ns: how long the presenter waited for a drawable): its slot, or -1. */
int hv_scroll_trace_commit(uint64_t capture, uint64_t wait_ns, uint64_t scanout);
/* That frame's presentation callback (MTLDrawable.presentedTime, in hv_scroll_trace_now's clock, or 0 if unavailable). */
void hv_scroll_trace_shown(uint64_t capture, int slot, uint64_t presented);

#endif
