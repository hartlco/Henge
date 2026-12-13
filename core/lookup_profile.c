/* HV_PROF_LOOKUPS=1. Use the existing guest process sampler, whose lifetime is
   bounded by VM start and stop. No extra sampler thread or changes to guest code.
   Only the kicker updates counts and history. Translators publish site labels
   before blocks can run. Flushes and evictions invalidate pending observations. */
#include "lookup_profile.h"

#include <mach/mach.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PROCESSES 128
#define HISTORY 1024
#define WINDOW_NS (10ull * NSEC_PER_SEC)

typedef struct {
    unsigned user, kernel, hits, paths[4], kinds[3], loop, read_loop, seen, same;
} Counts;

typedef struct {
    char name[24];
    Counts counts;
} Process;

typedef struct {
    uint64_t thread, space, page, time;
    size_t tag;
    unsigned epoch;
} Observation;

struct HvLookupProfile {
    _Atomic unsigned epoch;
    uint64_t start;
    unsigned busy, host, skipped, failed, nproc, interval;
    Counts total;
    Process proc[PROCESSES];
    Observation recent[HISTORY];
    size_t words;
    _Atomic uint16_t labels[];
};

void hv_lookup_start(HvMachine *m) {
    size_t words = m->jit.capacity;
    size_t bytes = sizeof(HvLookupProfile) + ((words + 7) / 8) * sizeof(uint16_t);
    HvLookupProfile *p = calloc(1, bytes);
    if (!p) {
        fprintf(stderr, "jit-lookups: allocation failed, sampling disabled\n");
        return;
    }
    p->words = words;
    p->start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    m->lookups = p;
    fprintf(stderr, "jit-lookups: sampling enabled, %zu KiB including site labels, 10 s reports\n", bytes / 1024);
}

void hv_lookup_invalidate(HvLookupProfile *p) {
    atomic_fetch_add(&p->epoch, 1);
}

/* Clear reused chunks before placement. JIT chunks and ring segments need only
   be aligned to two words, so preserve labels belonging to neighboring chunks. */
void hv_lookup_clear(HvLookupProfile *p, size_t start, size_t words) {
    if (start >= p->words || words > p->words - start) return;
    size_t end = start + words;
    for (size_t i = start / 8; i < (end + 7) / 8; i++) {
        if (8 * i < start || 8 * i + 8 > end) {
            uint16_t old = atomic_load_explicit(&p->labels[i], memory_order_relaxed);
            size_t tag = 8 * i + (old & 7);
            if (tag >= start && tag < end)
                atomic_compare_exchange_strong_explicit(&p->labels[i], &old, 0, memory_order_relaxed, memory_order_relaxed);
            continue;
        }
        atomic_store_explicit(&p->labels[i], 0, memory_order_relaxed);
    }
}

/* One label per eight JIT words (32 MiB for a 512 MiB cache). Each check
   emits at least eight words from its tag to the next tag. Its addend
   follows one, four or five words later, possibly in the next group of eight.
   Unknown instruction shapes stay unlabelled. */
void hv_lookup_mark(HvLookupProfile *p, HvLookupSite s, unsigned distance) {
    if (s.tag >= p->words || distance >= p->words - s.tag || (distance != 1 && distance != 4 && distance != 5)) return;
    unsigned label = (unsigned)(s.tag & 7) | (distance == 1) << 15 | (distance == 5) << 3 | s.path << 4 | s.loop << 6 |
                     s.kind << 8 | s.reg << 9 | s.kernel << 14;
    atomic_store_explicit(&p->labels[s.tag / 8], (uint16_t)label, memory_order_relaxed);
}

HvLookupSite hv_lookup_at(const HvLookupProfile *p, size_t word) {
    if (word < p->words) {
        for (size_t i = word / 8;; i--) {
            unsigned v = atomic_load_explicit(&p->labels[i], memory_order_relaxed);
            size_t tag = i * 8 + (v & 7);
            unsigned distance = v >> 15 ? 1 : 4 + ((v >> 3) & 1);
            if (v && (word == tag || word == tag + distance))
                return (HvLookupSite){tag, (v >> 4) & 3, (v >> 6) & 3,
                    word == tag ? (v >> 8) & 1 : HV_LOOKUP_ADDEND, (v >> 9) & 31, (v >> 14) & 1};
            if (!i || i != word / 8 || word % 8 >= 5) break;
        }
    }
    return (HvLookupSite){0};
}

static void count(Counts *c, HvLookupSite s, int kernel, int seen, int same) {
    if (kernel) { c->kernel += s.path != 0; return; }
    c->user++;
    if (!s.path) return;
    c->hits++;
    c->paths[s.path]++;
    c->kinds[s.kind]++;
    c->loop += s.loop != HV_LOOKUP_NO_LOOP;
    c->read_loop += s.loop == HV_LOOKUP_READ_LOOP;
    c->seen += seen;
    c->same += same;
}

static Counts *process_counts(HvLookupProfile *p, const char *name) {
    unsigned i = 0;
    while (i < p->nproc && strcmp(p->proc[i].name, name)) i++;
    if (i == PROCESSES) return &p->proc[PROCESSES - 1].counts;
    if (i == p->nproc) {
        strlcpy(p->proc[i].name, i == PROCESSES - 1 ? "(other)" : name, sizeof p->proc[i].name);
        p->nproc++;
    }
    return &p->proc[i].counts;
}

/* Compare two samples of the same check within one second. A repeat is
   evidence about locality, never a permission check or a count of iterations.
   Neither guest addresses nor register values are printed. */
static void observe(HvLookupProfile *p, const char *name, HvLookupSite site, int kernel,
                    uint64_t thread, uint64_t space, unsigned epoch, uint64_t address, uint64_t now) {
    int seen = 0, same = 0;
    if (!kernel && site.path && thread && site.reg < 29) {
        size_t h = (site.tag ^ (thread >> 5)) * 2654435761u;
        Observation *o = &p->recent[(h >> 8) % HISTORY];
        uint64_t page = address >> HV_TLB_PAGE_BITS;
        seen = o->thread == thread && o->space == space && o->epoch == epoch && o->tag == site.tag &&
               now - o->time <= NSEC_PER_SEC;
        same = seen && o->page == page;
        *o = (Observation){thread, space, page, now, site.tag, epoch};
    }
    count(&p->total, site, kernel, seen, same);
    if (!kernel) count(process_counts(p, name), site, kernel, seen, same);
}

void hv_lookup_sample(HvCpu *cpu, uint64_t thread, const char *name) {
    HvMachine *m = cpu->m;
    HvLookupProfile *p = m->lookups;
    mach_port_t t = cpu->pc_state->thread;
    thread_basic_info_data_t ti;
    mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
    if (!t || thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&ti, &n) != KERN_SUCCESS) {
        p->failed++;
        return;
    }
    if (ti.run_state != TH_STATE_RUNNING) return;
    p->busy++;
    unsigned epoch = atomic_load(&p->epoch);
    uint64_t space = __atomic_load_n(&cpu->ttbr0_el1, __ATOMIC_RELAXED);
    int kernel = cpu->el != 0;
    arm_thread_state64_t state;
    n = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(t, ARM_THREAD_STATE64, (thread_state_t)&state, &n) != KERN_SUCCESS) {
        p->skipped++;
        return;
    }
    uintptr_t pc = arm_thread_state64_get_pc(state), base = (uintptr_t)m->jit.base;
    if (pc < base || (pc - base) / 4 >= p->words) { p->host++; return; }
    HvLookupSite site = hv_lookup_at(p, (pc - base) / 4);
    if (epoch != atomic_load(&p->epoch) || __atomic_load_n(&cpu->tpidr_el1, __ATOMIC_RELAXED) != thread ||
        __atomic_load_n(&cpu->ttbr0_el1, __ATOMIC_RELAXED) != space || (cpu->el != 0) != kernel ||
        (site.path && site.kernel != (unsigned)kernel)) {
        p->skipped++;
        return;
    }
    observe(p, name, site, kernel, thread, space, epoch, site.reg < 29 ? state.__x[site.reg] : 0,
            clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

static int by_hits(const void *a, const void *b) {
    const Process *x = a, *y = b;
    return (x->counts.hits < y->counts.hits) - (x->counts.hits > y->counts.hits);
}

static void print_counts(unsigned interval, const char *name, const Counts *c) {
    fprintf(stderr, "jit-lookups %u: user-jit %u, lookups %u (single %u, grouped %u, fallback %u), "
            "read %u, write %u, addend %u, in-loop %u, read-only-loop %u, same-page %u/%u, process %s\n",
            interval, c->user, c->hits, c->paths[HV_LOOKUP_SINGLE], c->paths[HV_LOOKUP_GROUP], c->paths[HV_LOOKUP_COPY],
            c->kinds[HV_LOOKUP_READ], c->kinds[HV_LOOKUP_WRITE], c->kinds[HV_LOOKUP_ADDEND], c->loop, c->read_loop,
            c->same, c->seen, name);
}

void hv_lookup_report(HvMachine *m, int final) {
    HvLookupProfile *p = m->lookups;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!final && now - p->start < WINDOW_NS) return;
    if (p->busy || p->failed) {
        unsigned n = ++p->interval;
        fprintf(stderr, "jit-lookups %u: %.1f s, busy %u, host %u, skipped %u, thread errors %u, kernel lookups %u\n",
                n, (double)(now - p->start) / NSEC_PER_SEC, p->busy, p->host, p->skipped, p->failed, p->total.kernel);
        print_counts(n, "(total)", &p->total);
        qsort(p->proc, p->nproc, sizeof(Process), by_hits);
        for (unsigned i = 0; i < p->nproc && i < 10 && p->proc[i].counts.hits; i++)
            print_counts(n, p->proc[i].name, &p->proc[i].counts);
        memset(p->proc, 0, p->nproc * sizeof(Process));
        p->total = (Counts){0};
        p->busy = p->host = p->skipped = p->failed = p->nproc = 0;
    }
    p->start = now;
}
