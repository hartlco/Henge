#include "scroll_trace.h"

#include "machine.h"

#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { window_ns = 2000000000, slow_ns = 25000000, lead_ns = 150000000, max_frames = 512, max_inputs = 2048 };

/* A frame as it went to the display: when, when it was on screen, and the running counters then. Two frames' counters
   apart are what happened between them. */
typedef struct {
    uint64_t commit, shown; /* ns from the capture's start; shown 0: never reported */
    uint64_t wait;          /* ns the presenter waited for a drawable before it */
    uint64_t evictions, evict_ticks, translate_ticks, translations, idle_ticks;
    uint32_t faults, pageins; /* the task's, 32 bits: differences wrap correctly */
    uint64_t decompressions, swapins;
    uint64_t inputs;
    uint64_t counts[HV_ST_N];
} Frame;

typedef struct {
    uint64_t range_ns;
    unsigned ranges, batches, fallbacks, frames, inputs;
    int cpus, why; /* the CPUs' class as the first input came (HV_QOS_*, before it moved them; -1: no efficiency cores), HvQos.why */
    uint32_t input_at[max_inputs]; /* ns from the first scroll input */
    Frame frame[max_frames];
} ScrollSample;

_Atomic uint64_t hv_scroll_trace_start_ns;
_Atomic uint64_t hv_scroll_trace_counts[HV_ST_N];
/* The capture timestamp until the first guest swap, then its absolute time. */
static _Atomic uint64_t first_swap;
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static ScrollSample sample;
static int enabled;
static HvMachine *machine;

uint64_t hv_scroll_trace_now(void) {
    /* MTLDrawable.presentedTime uses the same host uptime, in seconds. */
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

void hv_scroll_trace_setup(struct HvMachine *m) {
    const char *e = getenv("HV_SCROLL_TRACE");
    hv_scroll_trace_cancel();
    machine = m;
    enabled = e && !strcmp(e, "1");
}

static int in_capture(uint64_t capture, uint64_t at) {
    return capture && capture == hv_scroll_trace_active() && at - capture < window_ns;
}

void hv_scroll_trace_range(uint64_t capture, uint64_t since) {
    uint64_t end = hv_scroll_trace_now();
    os_unfair_lock_lock(&lock);
    if (in_capture(capture, since)) {
        sample.ranges++;
        sample.range_ns += (end < capture + window_ns ? end : capture + window_ns) - since;
    }
    os_unfair_lock_unlock(&lock);
}

void hv_scroll_trace_batch(uint64_t capture, uint64_t first_fallback) {
    uint64_t at = first_fallback ? first_fallback : hv_scroll_trace_now();
    os_unfair_lock_lock(&lock);
    if (in_capture(capture, at)) {
        sample.batches++;
        if (first_fallback) sample.fallbacks++;
    }
    os_unfair_lock_unlock(&lock);
}

void hv_scroll_trace_input(void) {
    if (!enabled) return;
    hv_scroll_trace_begin();
    uint64_t now = hv_scroll_trace_now();
    os_unfair_lock_lock(&lock);
    uint64_t capture = hv_scroll_trace_active();
    if (in_capture(capture, now)) {
        if (sample.inputs < max_inputs) sample.input_at[sample.inputs] = (uint32_t)(now - capture);
        sample.inputs++;
    }
    os_unfair_lock_unlock(&lock);
}

void hv_scroll_trace_swap(void) {
    uint64_t capture = hv_scroll_trace_active();
    if (!capture) return;
    atomic_fetch_add_explicit(&hv_scroll_trace_counts[HV_ST_SWAPS], 1, memory_order_relaxed);
    /* Called with the screen lock held. Record just the first handoff without
       taking the trace lock or letting a late swap overwrite a newer trace. */
    if (atomic_load_explicit(&first_swap, memory_order_relaxed) == capture) {
        uint64_t now = hv_scroll_trace_now();
        if (now - capture < window_ns) atomic_compare_exchange_strong(&first_swap, &capture, now);
    }
}

/* The counters, read outside the lock (two system calls). */
static void read_counters(Frame *f) {
    HvMachine *m = machine;
    if (m) {
        f->evictions = m->stats.evictions, f->evict_ticks = m->stats.evict_ticks;
        f->translate_ticks = m->stats.translate_ticks, f->translations = m->stats.translations;
        uint64_t idle = 0;
        for (int i = 0; i < m->ncpus && i < HV_MAX_CPUS; i++) idle += m->percpu[i].stats.wfi_ticks;
        f->idle_ticks = idle;
    }
    task_events_info_data_t ev;
    mach_msg_type_number_t n = TASK_EVENTS_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&ev, &n) == KERN_SUCCESS)
        f->faults = (uint32_t)ev.faults, f->pageins = (uint32_t)ev.pageins;
    static mach_port_t host;
    if (!host) host = mach_host_self();
    vm_statistics64_data_t vs;
    n = HOST_VM_INFO64_COUNT;
    if (host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vs, &n) == KERN_SUCCESS)
        f->decompressions = vs.decompressions, f->swapins = vs.swapins;
    for (int k = 0; k < HV_ST_N; k++) f->counts[k] = atomic_load_explicit(&hv_scroll_trace_counts[k], memory_order_relaxed);
}

int hv_scroll_trace_commit(uint64_t capture, uint64_t wait_ns) {
    if (!capture) return -1;
    Frame f = {.wait = wait_ns};
    read_counters(&f);
    uint64_t now = hv_scroll_trace_now();
    int slot = -1;
    os_unfair_lock_lock(&lock);
    if (in_capture(capture, now) && sample.frames < max_frames) {
        f.commit = now - capture;
        f.inputs = sample.inputs;
        slot = (int)sample.frames++;
        sample.frame[slot] = f;
    }
    os_unfair_lock_unlock(&lock);
    return slot;
}

void hv_scroll_trace_shown(uint64_t capture, int slot, uint64_t presented) {
    os_unfair_lock_lock(&lock);
    if (slot >= 0 && (unsigned)slot < sample.frames && capture == hv_scroll_trace_active() && presented > capture)
        sample.frame[slot].shown = presented - capture;
    os_unfair_lock_unlock(&lock);
}

static double ticks_ms(uint64_t ticks) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)ticks * tb.numer / tb.denom / 1e6;
}

#define D(field) (b->field - a->field)
/* What happened between two frames shown more than slow_ns apart. */
static void report_gap(const Frame *a, const Frame *b, uint64_t waited, uint64_t before, int ncpus) {
    double gap = (double)(b->shown - a->shown) / 1e6, apart = (double)(b->commit - a->commit) / 1e6;
    double idle = apart > 0 ? 100.0 * ticks_ms(D(idle_ticks)) / apart : 0;
    char why[64];
    if (waited) snprintf(why, sizeof why, "an input waited %.0f ms", (double)waited / 1e6);
    else snprintf(why, sizeof why, "the last input %.0f ms before it", (double)before / 1e6);
    fprintf(stderr, "hengevm: scroll-trace gap %.0f ms at %.2f s (%s): sent to the display %.0f ms apart, %.0f ms "
            "waiting for a drawable; the Mac handed over %llu frame%s; GPU worker %.1f ms replaying, GPU %.1f ms, %llu shaders compiled "
            "(%.0f ms); code cache emptied %llu times (%.1f ms); translating %.1f ms (%llu blocks); Mac CPUs idle %.0f%% of %d00%%; "
            "page faults %llu (page-ins %llu), iPad decompressions %llu, swap-ins %llu\n",
            gap, (double)a->shown / 1e9, why, apart, (double)b->wait / 1e6,
            (unsigned long long)D(counts[HV_ST_SWAPS]), D(counts[HV_ST_SWAPS]) == 1 ? "" : "s", D(counts[HV_ST_EXEC_NS]) / 1e6, D(counts[HV_ST_GPU_NS]) / 1e6,
            (unsigned long long)D(counts[HV_ST_COMPILES]), D(counts[HV_ST_COMPILE_NS]) / 1e6,
            (unsigned long long)D(evictions), ticks_ms(D(evict_ticks)), ticks_ms(D(translate_ticks)), (unsigned long long)D(translations),
            idle, ncpus, (unsigned long long)D(faults), (unsigned long long)D(pageins), (unsigned long long)D(decompressions),
            (unsigned long long)D(swapins));
}
#undef D

/* Independent milestones. A cursor update can be submitted before the first
   guest swap, and presentation callbacks may be missing or out of order. */
static void report_first(const ScrollSample *s, uint64_t swap_ns) {
    char swap[32] = "none", submit[80] = "none", shown[48] = "unavailable";
    if (swap_ns) snprintf(swap, sizeof swap, "%.1f ms", swap_ns / 1e6);
    if (s->frames) {
        const Frame *f = &s->frame[0];
        snprintf(submit, sizeof submit, "%.1f ms (drawable wait %.1f ms)", f->commit / 1e6, f->wait / 1e6);
        const Frame *first = NULL;
        for (unsigned i = 0; i < s->frames; i++) {
            f = &s->frame[i];
            if (f->shown && (!first || f->shown < first->shown)) first = f;
        }
        if (first) snprintf(shown, sizeof shown, "%.1f ms (submitted %.1f ms)", first->shown / 1e6, first->commit / 1e6);
    }
    fprintf(stderr, "hengevm: scroll-trace first after input: guest swap %s, Metal submit %s, earliest reported presentation %s\n",
            swap, submit, shown);
}

static void report(void *context) {
    uint64_t capture = (uintptr_t)context;
    os_unfair_lock_lock(&lock);
    if (capture != hv_scroll_trace_active()) {
        os_unfair_lock_unlock(&lock);
        return;
    }
    ScrollSample *s = malloc(sizeof *s);
    if (s) *s = sample;
    uint64_t swap = atomic_load(&first_swap);
    atomic_store(&hv_scroll_trace_start_ns, 0);
    os_unfair_lock_unlock(&lock);
    if (!s) return;

    report_first(s, swap > capture ? swap - capture : 0);
    /* No on-screen times at all (a layer nothing displays, as in the lab): the times frames went to the display. */
    int sent_only = 1;
    for (unsigned f = 0; f < s->frames && sent_only; f++) sent_only = !s->frame[f].shown;
    if (sent_only)
        for (unsigned f = 0; f < s->frames; f++) s->frame[f].shown = s->frame[f].commit;
    unsigned ni = s->inputs < max_inputs ? s->inputs : max_inputs, shown = 0, during = 0, quiet = 0;
    const Frame *prev = NULL;
    double first = -1, longest = 0;
    enum { worst_n = 3 };
    struct { const Frame *a, *b; uint64_t waited, before; } worst[worst_n] = {{0}};
    unsigned in = 0;
    for (unsigned f = 0; f < s->frames; f++) {
        const Frame *b = &s->frame[f];
        if (!b->shown || (prev && b->shown <= prev->shown)) continue;
        shown++;
        if (first < 0) first = (double)b->shown / 1e6;
        if (prev && b->shown - prev->shown > slow_ns) {
            /* Scrolling: an input in the gap or just before it (macOS animates a wheel step, and a flick runs on). */
            uint64_t from = prev->shown > lead_ns ? prev->shown - lead_ns : 0, waited = 0, before = 0;
            int near = 0;
            while (in < ni && s->input_at[in] < from) in++;
            for (unsigned k = in; k < ni && s->input_at[k] <= b->shown; k++) {
                near = 1;
                if (s->input_at[k] > prev->shown) {
                    waited = b->shown - s->input_at[k];
                    break;
                }
                before = prev->shown - s->input_at[k];
            }
            if (near) {
                during++;
                double gap = (double)(b->shown - prev->shown) / 1e6;
                if (gap > longest) longest = gap;
                for (int w = 0; w < worst_n; w++)
                    if (!worst[w].a || b->shown - prev->shown > worst[w].b->shown - worst[w].a->shown) {
                        memmove(&worst[w + 1], &worst[w], (worst_n - 1 - w) * sizeof worst[0]);
                        worst[w].a = prev, worst[w].b = b, worst[w].waited = waited, worst[w].before = before;
                        break;
                    }
            } else {
                quiet++;
            }
        }
        prev = b;
    }
    const char *cpus = s->cpus == HV_QOS_SLOW ? "; CPUs on efficiency cores at the first input"
                     : s->cpus == HV_QOS_POINTER ? "; CPUs in the pointer class at the first input"
                     : s->cpus != HV_QOS_FAST ? ""
                     : s->why == 2 ? "; CPUs fast for the start at the first input"
                     : s->why == 1 ? "; CPUs fast for load at the first input" : "; CPUs fast for input at the first input";
    fprintf(stderr, "hengevm: scroll-trace 2s: %u inputs, %u frames %s (the first %.1f ms after the first input); gaps over 25 ms: "
            "%u while scrolling (longest %.0f ms), %u with no input near; kernel scans (>64 MiB)=%u elapsed=%.3f ms; fallback batches=%u/%u%s%s\n",
            s->inputs, shown, sent_only ? "sent to the display (no on-screen times)" : "shown", first, during, longest, quiet, s->ranges, s->range_ns / 1e6, s->fallbacks, s->batches,
            s->frames >= max_frames || s->inputs > max_inputs ? " (some not recorded)" : "", cpus);
    int ncpus = machine ? machine->ncpus : 0;
    for (int w = 0; w < worst_n && worst[w].a; w++) report_gap(worst[w].a, worst[w].b, worst[w].waited, worst[w].before, ncpus);
    free(s);
}

void hv_scroll_trace_begin(void) {
    if (hv_scroll_trace_active()) return;
    os_unfair_lock_lock(&lock);
    if (hv_scroll_trace_active()) {
        os_unfair_lock_unlock(&lock);
        return;
    }
    uint64_t start = hv_scroll_trace_now();
    sample.range_ns = 0;
    sample.ranges = sample.batches = sample.fallbacks = sample.frames = sample.inputs = 0;
    /* The scrolling paths come here before hv_qos_input: a first frame that took long may have waited for the CPUs to
       come back from the efficiency cores (issue #36). */
    HvMachine *m = machine;
    sample.cpus = m && m->qos.on ? __atomic_load_n(&m->qos.apply, __ATOMIC_RELAXED) : -1;
    sample.why = m ? m->qos.why : 0;
    for (int k = 0; k < HV_ST_N; k++) atomic_store_explicit(&hv_scroll_trace_counts[k], 0, memory_order_relaxed);
    atomic_store(&first_swap, start);
    atomic_store(&hv_scroll_trace_start_ns, start);
    os_unfair_lock_unlock(&lock);
    /* A presentation handler can arrive after its on-screen timestamp. */
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, window_ns + 250ll * NSEC_PER_MSEC),
                     dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), (void *)(uintptr_t)start, report);
}

void hv_scroll_trace_cancel(void) {
    os_unfair_lock_lock(&lock);
    atomic_store(&hv_scroll_trace_start_ns, 0);
    os_unfair_lock_unlock(&lock);
}
