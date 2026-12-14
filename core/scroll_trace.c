#include "scroll_trace.h"
#include "scroll_memory.h"

#include "machine.h"

#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { window_ns = 2000000000, slow_ns = 25000000, lead_ns = 150000000, max_frames = 512, max_inputs = 2048, max_wheels = 256 };

/* The first swap often has no preceding frame in this capture. Sample the
   guest at delivery and swap, separately from work on the host GPU. */
typedef struct {
    uint64_t compiler, windowserver, other;
} GuestSamples;

static GuestSamples guest_samples(void) {
    return (GuestSamples){
        atomic_load_explicit(&hv_scroll_trace_counts[HV_ST_GUEST_COMPILER], memory_order_relaxed),
        atomic_load_explicit(&hv_scroll_trace_counts[HV_ST_WINDOWSERVER], memory_order_relaxed),
        atomic_load_explicit(&hv_scroll_trace_counts[HV_ST_GUEST_OTHER], memory_order_relaxed)
    };
}

typedef struct {
    uint64_t at;
    GuestSamples samples;
} Swap;

typedef struct {
    uint64_t input, dispatched, submitted, delivered; /* absolute uptime in ns */
    GuestSamples samples;
    uint32_t end, count; /* mouse ring positions wrap at 32 bits */
    HvWheelState state;
} Wheel;

typedef enum { UNREPORTED, ZERO_TIME, INVALID_TIME, PRESENTED, NO_FRAME } Presentation;
/* A frame as it went to the display: when, when it was on screen, and the running counters then. Two frames' counters
   apart are what happened between them. */
typedef struct {
    uint64_t commit, shown; /* ns from the capture's start; shown 0: no valid presentation */
    Presentation presentation;
    uint64_t scanout;       /* absolute uptime, 0 for a pre-capture frame */
    uint64_t wait;          /* ns the presenter waited for a drawable before it */
    uint64_t evictions, evict_ticks, translate_ticks, translations, idle_ticks;
    HvHostMem task;
    uint64_t decompressions, swapins; /* system-wide */
    uint64_t inputs;
    uint64_t counts[HV_ST_N];
} Frame;

typedef struct {
    uint64_t range_ns;
    unsigned ranges, batches, fallbacks, frames, inputs;
    int cpus, why, ncpus, detail; /* the CPUs' class and reason at the first input */
    unsigned fingers, wheels, overflow, suppressed, pending, swaps;
    HvHostMem start_memory;
    uint64_t session;
    Swap swap[max_frames];
    Wheel wheel[max_wheels];
    uint64_t input_at[max_inputs]; /* ns from the first scroll input */
    Frame frame[max_frames];
} ScrollSample;

_Atomic uint64_t hv_scroll_trace_start_ns;
_Atomic uint64_t hv_scroll_trace_counts[HV_ST_N];
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static ScrollSample sample;
static HvScrollHistory memory_history;
static uint64_t session;
static int enabled;
static HvMachine *machine;

uint64_t hv_scroll_trace_now(void) {
    /* MTLDrawable.presentedTime uses the same host uptime, in seconds. */
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

void hv_scroll_trace_setup(struct HvMachine *m) {
    const char *e = getenv("HV_SCROLL_TRACE");
    os_unfair_lock_lock(&lock);
    atomic_store(&hv_scroll_trace_start_ns, 0);
    session++;
    memory_history = (HvScrollHistory){0};
    machine = m;
    enabled = e && !strcmp(e, "2") ? 2 : e && !strcmp(e, "1");
    os_unfair_lock_unlock(&lock);
}

unsigned hv_scroll_trace_memory(uint32_t *wait_ms, uint32_t *swap_mb, uint32_t *decompressed_mb) {
    HvScrollWait worst;
    os_unfair_lock_lock(&lock);
    unsigned count = hv_scroll_recent(&memory_history, hv_scroll_trace_now(), &worst);
    os_unfair_lock_unlock(&lock);
    *wait_ms = worst.wait_ms;
    *swap_mb = worst.swap_mb;
    *decompressed_mb = worst.decompressed_mb;
    return count;
}

static int in_capture(uint64_t capture, uint64_t at) {
    return capture && capture == hv_scroll_trace_active() && at >= capture;
}

void hv_scroll_trace_range(uint64_t capture, uint64_t since) {
    uint64_t end = hv_scroll_trace_now();
    os_unfair_lock_lock(&lock);
    if (in_capture(capture, since)) {
        sample.ranges++;
        sample.range_ns += end - since;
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

static void begin_locked(void);

static HvWheelTicket input(int wheel) {
    HvWheelTicket t = {0};
    if (!enabled) return t;
    os_unfair_lock_lock(&lock);
    begin_locked();
    uint64_t capture = hv_scroll_trace_active(), now = hv_scroll_trace_now();
    if (capture) {
        if (sample.inputs < max_inputs) sample.input_at[sample.inputs] = now - capture;
        sample.inputs++;
        if (!wheel) sample.fingers++;
        else if (sample.wheels == max_wheels) sample.overflow++;
        else {
            t = (HvWheelTicket){capture, sample.wheels++};
            sample.wheel[t.slot] = (Wheel){.input = now, .state = HV_WHEEL_QUEUED};
        }
    }
    os_unfair_lock_unlock(&lock);
    return t;
}

void hv_scroll_trace_input(void) { input(0); }
HvWheelTicket hv_scroll_trace_wheel(void) { return input(1); }

void hv_scroll_trace_dispatch(HvWheelTicket t, HvWheelState state) {
    if (!t.capture) return;
    os_unfair_lock_lock(&lock);
    if (t.capture == hv_scroll_trace_active() && t.slot < sample.wheels) {
        Wheel *w = &sample.wheel[t.slot];
        w->dispatched = hv_scroll_trace_now();
        w->state = state;
    }
    os_unfair_lock_unlock(&lock);
}

void hv_scroll_trace_submit(HvWheelTicket t, HvWheelState state, unsigned suppressed, uint32_t end, unsigned count) {
    if (!t.capture) return;
    os_unfair_lock_lock(&lock);
    if (t.capture == hv_scroll_trace_active() && t.slot < sample.wheels) {
        Wheel *w = &sample.wheel[t.slot];
        w->state = state;
        sample.suppressed += suppressed;
        if (state == HV_WHEEL_BUFFERED) {
            w->submitted = hv_scroll_trace_now();
            w->end = end;
            w->count = count;
            sample.pending++;
        }
    }
    os_unfair_lock_unlock(&lock);
}

void hv_scroll_trace_retire(uint32_t after, HvWheelState state) {
    os_unfair_lock_lock(&lock);
    if (sample.pending && hv_scroll_trace_active()) {
        for (unsigned i = 0; i < sample.wheels; i++) {
            Wheel *w = &sample.wheel[i];
            if (w->state != HV_WHEEL_BUFFERED || w->end - after >= w->count) continue;
            if (state == HV_WHEEL_DELIVERED) {
                if (w->end != after) break;
                w->delivered = hv_scroll_trace_now();
                w->samples = guest_samples();
            }
            w->state = state;
            sample.pending--;
            break;
        }
    }
    os_unfair_lock_unlock(&lock);
}

uint64_t hv_scroll_trace_scanout(void) {
    if (!hv_scroll_trace_active()) return 0;
    os_unfair_lock_lock(&lock);
    uint64_t now = hv_scroll_trace_now();
    if (hv_scroll_trace_active() && sample.swaps < max_frames)
        sample.swap[sample.swaps++] = (Swap){now, guest_samples()};
    os_unfair_lock_unlock(&lock);
    return now;
}

/* Read these counters outside the lock. */
static void read_counters(Frame *f) {
    HvMachine *m = machine;
    if (m) {
        f->evictions = m->stats.evictions, f->evict_ticks = m->stats.evict_ticks;
        f->translate_ticks = m->stats.translate_ticks, f->translations = m->stats.translations;
        uint64_t idle = 0;
        for (int i = 0; i < m->ncpus && i < HV_MAX_CPUS; i++) idle += m->percpu[i].stats.wfi_ticks;
        f->idle_ticks = idle;
    }
    hv_host_mem(&f->task);
    static mach_port_t host;
    if (!host) host = mach_host_self();
    vm_statistics64_data_t vs;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    if (host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vs, &n) == KERN_SUCCESS)
        f->decompressions = vs.decompressions, f->swapins = vs.swapins;
    for (int k = 0; k < HV_ST_N; k++) f->counts[k] = atomic_load_explicit(&hv_scroll_trace_counts[k], memory_order_relaxed);
}

int hv_scroll_trace_commit(uint64_t capture, uint64_t wait_ns, uint64_t scanout) {
    if (!capture) return -1;
    Frame f = {.wait = wait_ns, .scanout = scanout >= capture ? scanout : 0};
    read_counters(&f);
    uint64_t now = hv_scroll_trace_now();
    int slot = -1;
    os_unfair_lock_lock(&lock);
    if (in_capture(capture, now) && sample.frames < max_frames) {
        if (f.scanout > now) f.scanout = 0;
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
    if (slot >= 0 && (unsigned)slot < sample.frames && capture && capture == hv_scroll_trace_active()) {
        Frame *f = &sample.frame[slot];
        if (!presented) f->presentation = ZERO_TIME;
        else if (presented <= capture || presented - capture < f->commit) f->presentation = INVALID_TIME;
        else f->presentation = PRESENTED;
        f->shown = f->presentation == PRESENTED ? presented - capture : 0;
    }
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
            "page faults %u (page-ins %u), Henge decompressions %u, swap-in %.1f MB, iPad decompressions %llu, swap-ins %llu\n",
            gap, (double)a->shown / 1e9, why, apart, (double)b->wait / 1e6,
            (unsigned long long)D(counts[HV_ST_SWAPS]), D(counts[HV_ST_SWAPS]) == 1 ? "" : "s", D(counts[HV_ST_EXEC_NS]) / 1e6, D(counts[HV_ST_GPU_NS]) / 1e6,
            (unsigned long long)D(counts[HV_ST_COMPILES]), D(counts[HV_ST_COMPILE_NS]) / 1e6,
            (unsigned long long)D(evictions), ticks_ms(D(evict_ticks)), ticks_ms(D(translate_ticks)), (unsigned long long)D(translations),
            idle, ncpus, (unsigned)D(task.faults), (unsigned)D(task.pageins), (unsigned)D(task.decompressions),
            b->task.swapins >= a->task.swapins ? D(task.swapins) / 1048576.0 : 0, (unsigned long long)D(decompressions),
            (unsigned long long)D(swapins));
}
#undef D

typedef struct {
    uint64_t ns[max_wheels];
    unsigned count, over250;
} Times;

static void record(Times *t, uint64_t ns) {
    t->ns[t->count++] = ns;
    if (ns > 250 * NSEC_PER_MSEC) t->over250++;
}

static int order_ns(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void format_times(char *out, size_t cap, Times *t) {
    unsigned n = t->count;
    if (!n) { snprintf(out, cap, "-"); return; }
    qsort(t->ns, n, sizeof *t->ns, order_ns);
    snprintf(out, cap, "%u/%.2f/%.2f/%.2f/%u", n, t->ns[(n - 1) / 2] / 1e6,
             t->ns[(95 * n - 1) / 100] / 1e6, t->ns[n - 1] / 1e6, t->over250);
}

/* "Delivered" means the complete report including SYN reached the used
   ring. The next guest swap may be unrelated to the input. In particular,
   a stationary page need not redraw at all. Never count an older drawable
   presented after delivery as the response, or infer a wait from silence. */
static void report_wheels(const ScrollSample *s, uint64_t capture) {
    if (!s->wheels) return;
    static const char *names[HV_WHEEL_STATES] = {
        "queued", "dispatched", "expired", "stopped", "duplicate", "full", "buffered", "evicted",
        "bad-buffer", "delivered", "unavailable"
    };
    unsigned counts[HV_WHEEL_STATES] = {0}, submitted = 0;
    unsigned presentations[NO_FRAME + 1] = {0};
    static const char *status[] = {"unreported", "zero-time", "invalid", "presented", "no-frame"};
    enum { QUEUE, BUFFER, DELIVERY, SWAP, COMMIT, SHOWN, TO_COMMIT, TO_SHOWN, METRICS };
    Times times[METRICS] = {0};
    uint64_t last_slow_swap = 0;
    for (unsigned i = 0; i < s->wheels; i++) {
        const Wheel *w = &s->wheel[i];
        counts[w->state]++;
        if (w->dispatched) record(&times[QUEUE], w->dispatched - w->input);
        if (w->submitted) submitted++;
        uint64_t swap = 0, matched_swap = 0, commit = 0, shown = 0;
        int slot = -1;
        Presentation presentation = NO_FRAME;
        if (w->delivered) {
            record(&times[BUFFER], w->delivered - w->submitted);
            record(&times[DELIVERY], w->delivered - w->input);
            for (unsigned k = 0; k < s->swaps; k++) {
                const Swap *next = &s->swap[k];
                if (next->at < w->delivered) continue;
                swap = next->at;
                record(&times[SWAP], swap - w->delivered);
                if (s->detail || (swap - w->delivered > 250 * NSEC_PER_MSEC && swap != last_slow_swap)) {
                    GuestSamples a = w->samples, b = next->samples;
                    fprintf(stderr, "hengevm: wheel-guest step=%u delivery-to-swap=%.3f ms cpu-samples "
                            "MTLCompilerService=%llu WindowServer=%llu other=%llu\n", i, (swap - w->delivered) / 1e6,
                            (unsigned long long)(b.compiler - a.compiler), (unsigned long long)(b.windowserver - a.windowserver),
                            (unsigned long long)(b.other - a.other));
                    last_slow_swap = swap;
                }
                break;
            }
            for (unsigned k = 0; k < s->frames; k++) {
                const Frame *f = &s->frame[k];
                if (f->scanout < w->delivered) continue;
                /* Keep the swap, commit and callback of this drawable together.
                   A later redraw can't fill in a missing presentation time. */
                slot = (int)k;
                presentation = f->presentation;
                matched_swap = f->scanout;
                commit = capture + f->commit;
                record(&times[TO_COMMIT], commit - f->scanout);
                if (presentation == PRESENTED) {
                    shown = capture + f->shown;
                    record(&times[TO_SHOWN], shown - commit);
                }
                break;
            }
            presentations[presentation]++;
            if (commit) record(&times[COMMIT], commit - w->delivered);
            if (shown) record(&times[SHOWN], shown - w->delivered);
        }
        if (s->detail)
            fprintf(stderr, "hengevm: wheel-step %u %s queue=%.3f device=%.3f delivery=%.3f swap=%.3f commit=%.3f shown=%.3f "
                    "frame=%d status=%s matched-swap=%.3f input-ns=%llu delivery-ns=%llu\n",
                    i, names[w->state], w->dispatched ? (w->dispatched - w->input) / 1e6 : -1,
                    w->submitted ? (w->submitted - w->input) / 1e6 : -1,
                    w->delivered ? (w->delivered - w->input) / 1e6 : -1,
                    swap ? (swap - w->delivered) / 1e6 : -1, commit ? (commit - w->delivered) / 1e6 : -1,
                    shown ? (shown - w->delivered) / 1e6 : -1, slot, w->delivered ? status[presentation] : "undelivered",
                    matched_swap ? (matched_swap - w->delivered) / 1e6 : -1,
                    (unsigned long long)w->input, (unsigned long long)w->delivered);
    }
    fprintf(stderr, "hengevm: scroll-wheel steps=%u submitted=%u delivered=%u expired=%u stopped=%u duplicate=%u "
            "suppressed-axes=%u full=%u evicted=%u bad-buffer=%u unavailable=%u pending-queue=%u pending-device=%u "
            "pending-buffer=%u no-later-swap=%u overflow=%u\n",
            s->wheels, submitted, counts[HV_WHEEL_DELIVERED], counts[HV_WHEEL_EXPIRED], counts[HV_WHEEL_STOPPED],
            counts[HV_WHEEL_DUPLICATE], s->suppressed, counts[HV_WHEEL_FULL], counts[HV_WHEEL_EVICTED],
            counts[HV_WHEEL_BAD_BUFFER], counts[HV_WHEEL_UNAVAILABLE], counts[HV_WHEEL_QUEUED], counts[HV_WHEEL_DISPATCHED],
            counts[HV_WHEEL_BUFFERED], counts[HV_WHEEL_DELIVERED] - times[SWAP].count, s->overflow);
    char ms[METRICS][80];
    for (int i = 0; i < METRICS; i++) format_times(ms[i], sizeof ms[i], &times[i]);
    fprintf(stderr, "hengevm: scroll-wheel ms n/p50/p95/max/over250 queue=%s buffer=%s input-to-delivery=%s "
            "delivery-to-swap=%s delivery-to-commit=%s delivery-to-shown=%s\n",
            ms[QUEUE], ms[BUFFER], ms[DELIVERY], ms[SWAP], ms[COMMIT], ms[SHOWN]);
    if (s->detail || times[COMMIT].over250 || times[SHOWN].over250 || counts[HV_WHEEL_DELIVERED] != presentations[PRESENTED])
        fprintf(stderr, "hengevm: scroll-wheel drawable presented=%u unreported=%u zero-time=%u invalid=%u no-frame=%u "
                "swap-to-commit=%s commit-to-shown=%s\n", presentations[PRESENTED], presentations[UNREPORTED],
                presentations[ZERO_TIME], presentations[INVALID_TIME], presentations[NO_FRAME], ms[TO_COMMIT], ms[TO_SHOWN]);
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
    atomic_store(&hv_scroll_trace_start_ns, 0);
    os_unfair_lock_unlock(&lock);
    if (!s) return;

    report_wheels(s, capture);
    /* No on-screen times at all (a layer nothing displays, as in the lab): the times frames went to the display. */
    int sent_only = 1;
    for (unsigned f = 0; f < s->frames && sent_only; f++) sent_only = !s->frame[f].shown;
    if (sent_only)
        for (unsigned f = 0; f < s->frames; f++) s->frame[f].shown = s->frame[f].commit;
    unsigned ni = s->inputs < max_inputs ? s->inputs : max_inputs, shown = 0, during = 0, quiet = 0;
    HvScrollWait wait = {.start = capture};
    const Frame *prev = NULL;
    double first = -1, longest = 0;
    enum { worst_n = 3 };
    struct { const Frame *a, *b; uint64_t waited, before; } worst[worst_n] = {{0}};
    unsigned in = 0, pending = 0;
    for (unsigned f = 0; f < s->frames; f++) {
        const Frame *b = &s->frame[f];
        /* Memory counters are sampled at submission. A missing presentation
           timestamp must not stretch a short submission into the next input. */
        if (pending < ni && s->input_at[pending] <= b->commit) {
            const Frame *last = f ? &s->frame[f - 1] : NULL;
            uint64_t start = last ? last->commit : 0;
            if (start <= s->input_at[pending])
                hv_scroll_wait(&wait, last ? &last->task : &s->start_memory, &b->task, b->commit - start,
                               b->commit - s->input_at[pending], vm_kernel_page_size);
            while (pending < ni && s->input_at[pending] <= b->commit) pending++;
        }
        /* On iPad a frame can be visible even when its callback reports
           zero. Only adjacent, timed frames establish a presentation gap. */
        if (!b->shown) { prev = NULL; continue; }
        if (prev && b->shown <= prev->shown) { prev = b; continue; }
        shown++;
        if (!f) first = (double)b->shown / 1e6;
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
    if (shown && ni) {
        if (wait.wait_ms)
            fprintf(stderr, "hengevm: scroll memory: %u ms to submit, Henge read %.0f MB from swap, decompressed %u MB%s\n",
                    wait.wait_ms, (double)wait.swap_mb, wait.decompressed_mb, sent_only ? " (no presentation times)" : "");
        if (!sent_only) {
            os_unfair_lock_lock(&lock);
            if (s->session == session) hv_scroll_record(&memory_history, wait);
            os_unfair_lock_unlock(&lock);
        }
    }
    const char *cpus = s->cpus == HV_QOS_SLOW ? "; CPUs on efficiency cores at the first input"
                     : s->cpus == HV_QOS_POINTER ? "; CPUs in the pointer class at the first input"
                     : s->cpus != HV_QOS_FAST ? ""
                     : s->why == 2 ? "; CPUs fast for the start at the first input"
                     : s->why == 1 ? "; CPUs fast for load at the first input" : "; CPUs fast for input at the first input";
    char first_time[80];
    if (first >= 0) snprintf(first_time, sizeof first_time, "the first %.1f ms after the first input", first);
    else snprintf(first_time, sizeof first_time, "%s", s->frames ? "first frame time unavailable" : "no frame submitted");
    fprintf(stderr, "hengevm: scroll-trace 2s: %u inputs (%u trackpad samples), %u frames %s (%s); gaps over 25 ms: "
            "%u near input (longest %.0f ms), %u with no input near; kernel scans (>64 MiB)=%u elapsed=%.3f ms; fallback batches=%u/%u%s%s\n",
            s->inputs, s->fingers, shown, sent_only ? "sent to the display (no on-screen times)" : "shown", first_time, during, longest, quiet, s->ranges, s->range_ns / 1e6, s->fallbacks, s->batches,
            s->frames >= max_frames || s->swaps >= max_frames || s->inputs > max_inputs || s->overflow ? " (some not recorded)" : "", cpus);
    int ncpus = s->ncpus;
    for (int w = 0; w < worst_n && worst[w].a; w++) report_gap(worst[w].a, worst[w].b, worst[w].waited, worst[w].before, ncpus);
    free(s);
}

static void begin_locked(void) {
    if (hv_scroll_trace_active()) return;
    uint64_t start = hv_scroll_trace_now();
    sample.session = session;
    hv_host_mem(&sample.start_memory);
    sample.range_ns = 0;
    sample.fingers = sample.wheels = sample.overflow = sample.suppressed = sample.pending = sample.swaps = 0;
    sample.ncpus = machine ? machine->ncpus : 0;
    sample.detail = enabled == 2;
    sample.ranges = sample.batches = sample.fallbacks = sample.frames = sample.inputs = 0;
    /* The scrolling paths come here before hv_qos_input: a first frame that took long may have waited for the CPUs to
       come back from the efficiency cores (issue #36). */
    HvMachine *m = machine;
    sample.cpus = m && m->qos.on ? __atomic_load_n(&m->qos.apply, __ATOMIC_RELAXED) : -1;
    sample.why = m ? m->qos.why : 0;
    for (int k = 0; k < HV_ST_N; k++) atomic_store_explicit(&hv_scroll_trace_counts[k], 0, memory_order_relaxed);
    atomic_store(&hv_scroll_trace_start_ns, start);
    /* Keep counting through the end of the window. An unreported drawable
       remains unobserved, distinct from a measured late presentation. */
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, window_ns),
                     dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), (void *)(uintptr_t)start, report);
}

void hv_scroll_trace_begin(void) {
    os_unfair_lock_lock(&lock);
    begin_locked();
    os_unfair_lock_unlock(&lock);
}

void hv_scroll_trace_finish(void) {
    uint64_t capture = hv_scroll_trace_active();
    if (capture) report((void *)(uintptr_t)capture);
}

void hv_scroll_trace_cancel(void) {
    os_unfair_lock_lock(&lock);
    atomic_store(&hv_scroll_trace_start_ns, 0);
    os_unfair_lock_unlock(&lock);
}
