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

/* Counters the GPU side adds to while a capture runs. */
enum { HV_ST_SWAPS, HV_ST_EXEC_NS, HV_ST_GPU_NS, HV_ST_COMPILES, HV_ST_COMPILE_NS, HV_ST_N };
extern _Atomic uint64_t hv_scroll_trace_counts[HV_ST_N];
static inline void hv_scroll_trace_add(int k, uint64_t v) {
    if (hv_scroll_trace_active()) atomic_fetch_add_explicit(&hv_scroll_trace_counts[k], v, memory_order_relaxed);
}

struct HvMachine;
/* At each VM's start: on from HV_SCROLL_TRACE=1; the machine whose code cache and CPUs the report reads. */
void hv_scroll_trace_setup(struct HvMachine *m);
/* A scroll input (wheel step or trackpad fingers): starts a capture if none runs, and counts it. */
void hv_scroll_trace_input(void);
void hv_scroll_trace_begin(void);
void hv_scroll_trace_cancel(void);
uint64_t hv_scroll_trace_now(void);
void hv_scroll_trace_range(uint64_t capture, uint64_t since);
void hv_scroll_trace_batch(uint64_t capture, uint64_t first_fallback);
/* A guest scanout reached the presenter, before any drawable wait. */
void hv_scroll_trace_swap(void);
/* A frame going to the display (wait_ns: how long the presenter waited for a drawable): its slot, or -1. */
int hv_scroll_trace_commit(uint64_t capture, uint64_t wait_ns);
/* That frame on screen (MTLDrawable.presentedTime, in hv_scroll_trace_now's clock). */
void hv_scroll_trace_shown(uint64_t capture, int slot, uint64_t presented);

#endif
