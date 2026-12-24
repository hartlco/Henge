#include "machine.h"
#include "dispatch.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread/qos.h>
#include <TargetConditionals.h>
#include <sched.h>
#include <sys/mman.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mmu.h"
#include "native_calls.h"
#include "sysreg.h"

extern void hv_exit(void);
extern void hv_helper_entry(void);
extern void hv_helper_thunk(void);
extern void hv_chain_thunk(void);
extern void hv_ijc_thunk(void);
extern void hv_xjump_thunk(void);
extern void hv_xjump_call_thunk(void);

static int init_rest(HvMachine *m);

int hv_knob[HV_K_COUNT];
int hv_xjump_call;
static const char *const hv_knob_names[HV_K_COUNT] = {"HV_NO_RAS", "HV_SUPERBLOCKS", "HV_GROUPS", "HV_WFI_SPIN", "HV_FLUSH", "HV_K1", "HV_K2", "HV_K3", "HV_TLBT", "HV_JIT_CAP", "HV_RECHECK", "HV_SYNC_WAIT", "HV_SWITCH_FLUSH", "HV_RANGE_DROP", "HV_MOVIMM", "HV_PREDSTAT", "HV_WALK_LOG", "HV_HOIST_CHECK", "HV_IJC_PAGES", "HV_DNS_PROXY", "HV_JIT_SEGMENTS", "HV_TLB_FLUSH_ALL", "HV_STREAM_LOOPS", "HV_NATIVE_CALLS", "HV_PROFILE_VIMAGE", "HV_JIT_GATHER", "HV_JIT_REFILL", "HV_INDEXED_STREAMS", "HV_LOAD_FORWARD", "HV_DISPLAY_TIMER", "HV_LAST_REFRESH"};

static uint64_t proc_offs[5];
static void knobs_init(void) {
    proc_offs[0] = 0x3d8, proc_offs[1] = 0x18, proc_offs[2] = 0x5dd, proc_offs[3] = 0x4b0, proc_offs[4] = 0x1e6;
    const char *e = getenv("HV_PROC_OFFS");
    if (e) sscanf(e, "%lli,%lli,%lli", (long long *)&proc_offs[0], (long long *)&proc_offs[1], (long long *)&proc_offs[2]);
    if ((e = getenv("HV_THREAD_QOS_OFFS"))) sscanf(e, "%lli,%lli", (long long *)&proc_offs[3], (long long *)&proc_offs[4]);
    for (int i = 0; i < HV_K_COUNT; i++)
        hv_knob[i] = getenv(hv_knob_names[i]) ? atoi(getenv(hv_knob_names[i])) : 0;
    if (getenv("HV_NO_RAS") && !*getenv("HV_NO_RAS")) hv_knob[HV_K_NO_RAS] = 1;
    /* HV_SWITCH_FLUSH (skipping the local TLBI VMALLE1 xnu issues right after a process switch) is off unless asked
       since 2026-11-09: a checked skip on the phone found a kept user entry out of date (a stack page, no mapping),
       the stale state that flush exists to retire (xnu reusing a hardware ASID, which can leave every process's kept
       entries stale, not just the incoming one's). It was worth ~3% on a process-spawn loop; not worth guest memory. */
    if (!getenv("HV_IJC_PAGES")) hv_knob[HV_K_IJCPAGES] = 1;
    if (!getenv("HV_STREAM_LOOPS")) hv_knob[HV_K_STREAM_LOOPS] = 1;
    if (!getenv("HV_NATIVE_CALLS")) hv_knob[HV_K_NATIVE_CALLS] = 1;
    if (!getenv("HV_DISPLAY_TIMER")) hv_knob[HV_K_DISPLAY_TIMER] = 1;
    if (!getenv("HV_LAST_REFRESH")) hv_knob[HV_K_LAST_REFRESH] = 1;
    if (!getenv("HV_DNS_PROXY")) hv_knob[HV_K_DNSPROXY] = 1;
    if (!getenv("HV_RANGE_DROP")) hv_knob[HV_K_RANGEDROP] = 256;
    if (!getenv("HV_SYNC_WAIT")) hv_knob[HV_K_SYNCWAIT] = 1;
    hv_xjump_call = getenv("HV_XJUMP_CALL") ? atoi(getenv("HV_XJUMP_CALL")) != 0 : 1;
    if (!hv_xjump_call) fprintf(stderr, "hengevm: HV_XJUMP_CALL=0: cross-page jumps share one branch\n");
}

int hv_knob_set(HvMachine *m, const char *name, int value) {
    /* A measurement boundary must leave the translation cache warm. */
    if (!strcmp(name, "HV_VIMAGE_MARK") && hv_knob[HV_K_PROFILE_VIMAGE] == 1) {
        hv_vimage_mark(m, value);
        return 1;
    }
    for (int i = 0; i < HV_K_COUNT; i++)
        if (!strcmp(name, hv_knob_names[i])) {
            if (i == HV_K_PROFILE_VIMAGE) __atomic_add_fetch(&m->vimage_epoch, 1, __ATOMIC_RELAXED);
            hv_knob[i] = value;
            __atomic_store_n(&m->flush_pending, 1, __ATOMIC_SEQ_CST);
            hv_machine_kick_all(m);
            return 1;
        }
    return 0;
}

int hv_machine_init(HvMachine *m, size_t jit_bytes) {
    knobs_init();
    memset(m, 0, sizeof *m);
    if (hv_jit_region_open(&m->jit, jit_bytes) != 0) return -1;
    return init_rest(m);
}

int hv_machine_init_jit(HvMachine *m, void *rx, void *rw, size_t jit_bytes) {
    knobs_init();
    memset(m, 0, sizeof *m);
    if (hv_jit_region_attach(&m->jit, rx, rw, jit_bytes) != 0) return -1;
    return init_rest(m);
}

/* Efficiency cores (HvQos). HV_EFFICIENCY=background (the default on iOS) | utility | off (the default on the Mac
   tool): the class the CPU threads take when nobody is using the Mac and it is not busy. HV_EFFICIENCY_HOLD_MS: how
   long input keeps them fast (3000). HV_EFFICIENCY_UP / _DOWN: busy CPU threads, smoothed, at which they go fast
   without input (4.0: on efficiency cores the same work takes about twice the CPU time) and below which they go back
   (1.5, held for HV_EFFICIENCY_SETTLE_MS, 2000). Busy counts only the guest's foreground work, the share of the
   CPUs' samples whose guest thread has HV_EFFICIENCY_FG_QOS (4: default, xnu's legacy) or higher: macOS gives its
   chores (Spotlight, software update, trustd's database refresh, accessory updates) utility or background QoS, and
   on a Mac they would run on its efficiency cores too. 0 counts everything. HV_EFFICIENCY_THREAD_UP / _KEEP: see
   HvQos.thread_up. HV_EFFICIENCY_POINTER=default|utility|off: see HvQos.pointer_class (default on iOS, off on the
   Mac tool, like HV_EFFICIENCY). */
int hv_qos_base = QOS_CLASS_DEFAULT;

static void qos_init(HvMachine *m) {
    HvQos *q = &m->qos;
    const char *e = getenv("HV_EFFICIENCY");
#if TARGET_OS_IPHONE
    if (!e) e = "background";
#endif
    q->on = 1;
    if (e && !strcmp(e, "background")) q->slow = QOS_CLASS_BACKGROUND;
    else if (e && !strcmp(e, "utility")) q->slow = QOS_CLASS_UTILITY;
    else q->on = 0;
    const char *v;
    q->hold = (uint64_t)((v = getenv("HV_EFFICIENCY_HOLD_MS")) ? atoi(v) : 3000) * 24000;
    q->settle = (uint64_t)((v = getenv("HV_EFFICIENCY_SETTLE_MS")) ? atoi(v) : 2000) * 24000;
    q->period = 100 * 24000; /* 100 ms */
    q->up = (v = getenv("HV_EFFICIENCY_UP")) ? atof(v) : 4.0;
    q->down = (v = getenv("HV_EFFICIENCY_DOWN")) ? atof(v) : 1.5;
    /* Fast for the start (HV_EFFICIENCY_GRACE_S, 90): a boot is busy from the start, and long stretches of it run on
       one CPU, which never looks busy enough to go fast for load. A Mac restored from a file (hv_qos_restored) is
       already at its desktop: its start is HV_EFFICIENCY_RESTORE_GRACE_S (5), and from there the load checks keep it
       fast while macOS's foreground work stays up. What a restore wakes to is mostly catching up on the time it was
       saved (timers, PerfPowerServices, trustd), at utility QoS or lower. Lab M4, one saved desktop restored four times
       (issue #36): over 180 s 289 and 312 J with 90 s, 155 and 138 J with 5 s, the same guest instructions within
       noise; a scroll's first frame 25-61 ms while fast, 39-50 ms from the efficiency cores. */
    q->grace = (uint64_t)((v = getenv("HV_EFFICIENCY_GRACE_S")) ? atoi(v) : 90) * 24000000ull;
    q->grace_restored = (uint64_t)((v = getenv("HV_EFFICIENCY_RESTORE_GRACE_S")) ? atoi(v) : 5) * 24000000ull;
    q->fg_qos = (v = getenv("HV_EFFICIENCY_FG_QOS")) ? atoi(v) : 4;
    q->thread_up = (v = getenv("HV_EFFICIENCY_THREAD_UP")) ? atof(v) : 0.9;
    q->thread_keep = (v = getenv("HV_EFFICIENCY_THREAD_KEEP")) ? atof(v) : 0.35;
    v = getenv("HV_EFFICIENCY_POINTER");
#if TARGET_OS_IPHONE
    if (!v) v = "default"; /* an iPad left idle while only the pointer moved ran cooler and drew less battery (build 162) */
#endif
    if (v && !strcmp(v, "default")) q->pointer_class = QOS_CLASS_DEFAULT;
    else if (v && !strcmp(v, "utility")) q->pointer_class = QOS_CLASS_UTILITY;
    q->want = q->apply = HV_QOS_FAST;
}

/* Slow -> fast: input, the start (grace), more busy CPU threads than the efficiency cores carry (up, measured
   there), or a foreground guest thread running nearly all the time (thread_up). Fast -> slow: no input, past the
   start, busy below down (measured on the performance cores) for settle, and no such thread still above thread_keep.
   The start holds them fast as input does, but is counted apart (why 2): input is someone at the Mac. */
int hv_qos_decide(HvQos *q, uint64_t now, double busy, double top, int input) {
    int start = now < q->grace_until;
    if (top >= q->thread_up) q->held = 1; /* fast or slow: a thread that fills a CPU */
    else if (top < q->thread_keep) q->held = 0;
    if (busy >= q->down || q->held) q->low_since = 0; /* input does not restart it: idle through an input's hold, slow at its end */
    else if (!q->low_since) q->low_since = now;
    if (q->want == HV_QOS_SLOW) {
        if (input || start || busy >= q->up || q->held) q->want = HV_QOS_FAST;
    } else if (!input && !start && q->low_since && now - q->low_since >= q->settle) {
        q->want = HV_QOS_SLOW;
    }
    if (q->want == HV_QOS_FAST) q->why = input ? 0 : start ? 2 : 1;
    return q->want;
}

int hv_qos_apply(HvQos *q, uint64_t now, double busy, double top, int input, int pointer) {
    if (pointer && busy >= q->down) input = 1; /* pointing while the Mac works: as any input */
    int want = hv_qos_decide(q, now, busy, top, input);
    return want == HV_QOS_SLOW && pointer ? HV_QOS_POINTER : want;
}

/* One CPU at a time (eval_at taken with a compare-and-swap) measures how busy the CPU threads were; each CPU thread
   then moves itself, as only a thread can (pthread_set_qos_class_self_np). */
void hv_qos_follow(HvCpu *cpu, uint64_t now) {
    HvMachine *m = cpu->m;
    HvQos *q = &m->qos;
    uint64_t due = __atomic_load_n(&q->eval_at, __ATOMIC_RELAXED);
    if (now >= due && __atomic_compare_exchange_n(&q->eval_at, &due, now + q->period, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        uint64_t dt = q->last_eval ? now - q->last_eval : 0;
        double busy_ns = 0;
        for (int i = 0; i < m->ncpus && i < 8; i++) {
            mach_port_t t = m->percpu[i].thread;
            if (!t) continue;
            thread_basic_info_data_t ti;
            mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
            if (thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&ti, &n) != KERN_SUCCESS) continue;
            uint64_t ns = ((uint64_t)ti.user_time.seconds + (uint64_t)ti.system_time.seconds) * 1000000000ull +
                          ((uint64_t)ti.user_time.microseconds + (uint64_t)ti.system_time.microseconds) * 1000ull;
            if (q->cpu_ns[i] && ns >= q->cpu_ns[i]) busy_ns += (double)(ns - q->cpu_ns[i]);
            q->cpu_ns[i] = ns;
        }
        if (!q->last_eval) {
            uint64_t grace = q->restored ? q->grace_restored : q->grace;
            q->grace_until = now + grace;
            fprintf(stderr, "hengevm: efficiency cores: fast for the first %llu s (%s)\n", (unsigned long long)(grace / 24000000ull),
                    q->restored ? "restored from a file" : "the start");
        }
        q->last_eval = now;
        uint64_t fg = 0, all = 0; /* guest-thread samples since the last evaluation (an unread QoS counts as foreground) */
        for (int k = 0; k < 8; k++) {
            uint64_t c = __atomic_load_n(&q->qos_n[k], __ATOMIC_RELAXED), d = c - q->qos_seen[k];
            q->qos_seen[k] = c;
            all += d;
            if (!k || k >= q->fg_qos) fg += d;
        }
        if (dt) {
            double busy = busy_ns / ((double)dt * 125.0 / 3.0); /* 24 MHz ticks to ns */
            double a = (double)dt / (12000000.0 + (double)dt); /* about half a second */
            q->busy += (busy - q->busy) * a;
            q->fg_w += ((double)fg - q->fg_w) * a;
            q->all_w += ((double)all - q->all_w) * a;
            q->busy_fg = q->busy * (q->all_w >= 0.5 ? q->fg_w / q->all_w : 1.0); /* too few samples: all of it */
            int before = q->apply, why = q->why;
            q->ticks[before == HV_QOS_SLOW ? 2 : before == HV_QOS_POINTER ? 3 : why == 2 ? 4 : why] += dt;
            int input = now < __atomic_load_n(&q->input_until, __ATOMIC_RELAXED);
            int pointer = q->pointer_class && now - __atomic_load_n(&q->pointer_at, __ATOMIC_RELAXED) < q->hold;
            double top = (double)__atomic_load_n(&q->top_pm, __ATOMIC_RELAXED) / 1000.0;
            int apply = hv_qos_apply(q, now, q->busy_fg, top, input, pointer);
            if (apply != before) q->switches++;
            __atomic_store_n(&q->apply, apply, __ATOMIC_RELAXED);
        }
    }
    int want = __atomic_load_n(&q->apply, __ATOMIC_RELAXED);
    HvPerCpu *p = cpu->pc_state;
    if (want != p->qos_have) {
        pthread_set_qos_class_self_np(want == HV_QOS_SLOW ? (qos_class_t)q->slow : want == HV_QOS_POINTER ? (qos_class_t)q->pointer_class
                                                                                                        : (qos_class_t)hv_qos_base, 0);
        p->qos_have = want;
        hv_cpu_stats(cpu)->qos_moves++;
    }
}

/* Which guest process and QoS each CPU is running, sampled by the kicker every fourth millisecond while the CPU is
   active (one asleep in WFI is not: the samples are the CPUs' running time), for --stats and the efficiency cores.
   xnu keeps the current thread in TPIDR_EL1; from it thread->t_tro->tro_proc->p_name. HV_PROC_OFFS=t_tro,tro_proc,
   p_name: the offsets, macOS 15.6.1 (24G90) by default (current_thread_ro, current_proc and proc_selfname there). A
   name that is not plain text counts as "?": other versions need their own offsets, and their QoS is not read.
   HV_THREAD_QOS_OFFS=effective_policy,base_pri: the thread's fields thread_get_ipc_propagate_attr reads (24G90:
   0x4b0, 0x1e6). */
int hv_guest_qos(uint32_t effective_policy, int base_pri) {
    int qos = (int)(effective_policy >> 14 & 7); /* thep_qos */
    if (qos) return qos;
    /* None set (kernel threads, fixed-priority ones like WindowServer's): what thread_user_promotion_qos_for_pri
       makes of the base priority. */
    return base_pri > 45 ? 6 : base_pri > 36 ? 5 : base_pri > 30 ? 4 : base_pri > 19 ? 3 : base_pri >= 4 ? 2 : 1;
}

static int read_kva(HvCpu *cpu, uint64_t va, void *out, size_t n) {
    uint8_t *o = out;
    while (n) {
        HvWalk w;
        hv_mmu_walk(cpu, va, HV_ACC_READ, 1, &w);
        if (w.fsc) return -1;
        HvRam *ram = hv_ram_lookup(cpu->m, w.pa);
        size_t in_page = (size_t)(0x4000 - (va & 0x3fff));
        size_t k = n < in_page ? n : in_page;
        if (!ram || w.pa < ram->pa || w.pa - ram->pa + k > ram->size) return -1;
        memcpy(o, ram->host + (w.pa - ram->pa), k);
        o += k, va += k, n -= k;
    }
    return 0;
}

/* The same best-effort attribution for periodic samples and vImage entries. */
uint64_t hv_guest_process(HvCpu *cpu, char name[24]) {
    uint64_t thread = cpu->tpidr_el1, tro, proc;
    char raw[24];
    if (!(cpu->sctlr_el1 & 1) || thread >> 48 != 0xffff ||
        read_kva(cpu, thread + proc_offs[0], &tro, 8) || tro >> 48 != 0xffff ||
        read_kva(cpu, tro + proc_offs[1], &proc, 8) || proc >> 48 != 0xffff ||
        read_kva(cpu, proc + proc_offs[2], raw, sizeof raw - 1) || !raw[0]) return 0;
    raw[sizeof raw - 1] = 0;
    for (int i = 0; raw[i]; i++) if (raw[i] < 0x20 || raw[i] >= 0x7f) return 0;
    memcpy(name, raw, sizeof raw);
    return proc;
}

/* w: the time since the last sampling round (ticks), which this sample stands for. */
static void proc_sample(HvCpu *cpu, uint64_t w) {
    HvPerCpu *p = cpu->pc_state;
    if (!p) return;
    HvProcSample *t = p->procs;
    if (!t) {
        if (!(t = calloc(HV_PROC_SLOTS, sizeof *t))) return;
        __atomic_store_n(&p->procs, t, __ATOMIC_RELEASE);
    }
    uint32_t gen = __atomic_load_n(&cpu->m->proc_gen, __ATOMIC_RELAXED);
    if (p->proc_gen != gen) {
        for (int i = 0; i < HV_PROC_SLOTS; i++) __atomic_store_n(&t[i].n, 0, __ATOMIC_RELAXED), t[i].el1 = t[i].low = 0, t[i].proc = 0;
        p->proc_gen = gen;
    }
    uint64_t thread = cpu->tpidr_el1, proc = 0;
    char name[24] = "?";
    int qos = 0, idle = __atomic_load_n(&p->in_wait, __ATOMIC_RELAXED);
    if (idle) {
        strlcpy(name, "(idle wait)", sizeof name); /* the guest's idle loop, waiting in place */
        proc = 1;
    } else if ((proc = hv_guest_process(cpu, name))) {
        uint32_t policy;
        int16_t base_pri;
        /* Only where the name read right: the offsets fit this kernel. */
        if (name[0] != '?' && !read_kva(cpu, thread + proc_offs[3], &policy, 4) && !read_kva(cpu, thread + proc_offs[4], &base_pri, 2))
            qos = hv_guest_qos(policy, base_pri);
    }
    if (!idle) { /* only the kicker writes these */
        HvQos *q = &cpu->m->qos;
        uint64_t *c = &q->qos_n[qos];
        __atomic_store_n(c, *c + 1, __ATOMIC_RELAXED);
        if ((!qos || qos >= q->fg_qos) && thread >> 48 == 0xffff) { /* this foreground thread's time this second */
            uint32_t h = (uint32_t)((thread >> 4) * 0x9e3779b97f4a7c15ull >> 58);
            for (int k = 0; k < 64; k++) {
                int i = (int)((h + (uint32_t)k) & 63);
                if (q->thr[i].thread == thread || !q->thr[i].thread) {
                    q->thr[i].thread = thread, q->thr[i].ticks += w;
                    break;
                }
            }
        }
    }
    if (name[0] == '?') proc = 0;
    int el1 = cpu->el != 0, low = qos >= 1 && qos <= 3;
    uint32_t slot = (uint32_t)((proc >> 4) * 0x9e3779b97f4a7c15ull >> 59);
    for (int k = 0; k < HV_PROC_SLOTS; k++) {
        HvProcSample *s = &t[(slot + k) % HV_PROC_SLOTS];
        if (s->n && s->proc == proc) {
            __atomic_store_n(&s->n, s->n + 1, __ATOMIC_RELAXED);
            s->el1 += el1, s->low += low;
            return;
        }
        if (!s->n) {
            s->proc = proc;
            memcpy(s->name, name, sizeof s->name);
            s->el1 = el1, s->low = low;
            __atomic_store_n(&s->n, 1, __ATOMIC_RELEASE);
            return;
        }
    }
}

/* CPU thread. Best effort, as hv_guest_process: a walk that fails ends the list of callers. */
void hv_spike_sample(HvCpu *cpu, int32_t call, uint64_t pc) {
    HvPerCpu *p = cpu->pc_state;
    if (!p || ++p->spike_n % HV_SPIKE_EVERY) return;
    if (!p->spike) {
        HvSpikeSample *t = calloc(HV_SPIKE_SLOTS, sizeof *t);
        if (!t) return;
        __atomic_store_n(&p->spike, t, __ATOMIC_RELEASE);
    }
    uint32_t gen = __atomic_load_n(&cpu->m->spike_gen, __ATOMIC_RELAXED);
    if (p->spike_gen != gen) {
        for (int i = 0; i < HV_SPIKE_SLOTS; i++) __atomic_store_n(&p->spike[i].n, 0, __ATOMIC_RELAXED);
        p->spike_gen = gen, p->spike_lost = 0;
    }
    HvSpikeSample s = {.call = call, .name = "?"};
    uint64_t fp = cpu->x[29], fr[2] = {0, cpu->x[30]}, h = (uint32_t)call;
    s.at[0] = pc;
    for (int i = 1; i < HV_SPIKE_FRAMES; i++) {
        s.at[i] = cpu->el ? fr[1] | 0xffff800000000000ull : fr[1] & 0x7fffffffffffull; /* a signed return address: 47 bits are the address */
        if ((fp & 15) || fp < 4096 || read_kva(cpu, fp, fr, sizeof fr) || fr[0] <= fp) break;
        fp = fr[0];
    }
    hv_guest_process(cpu, s.name);
    for (int i = 0; i < HV_SPIKE_FRAMES; i++) h = (h ^ s.at[i]) * 0x9e3779b97f4a7c15ull;
    for (int k = 0; k < HV_SPIKE_SLOTS; k++) {
        HvSpikeSample *t = &p->spike[((h >> 58) + (uint32_t)k) % HV_SPIKE_SLOTS];
        uint32_t n = t->n;
        if (n && (t->call != call || memcmp(t->at, s.at, sizeof s.at) || strncmp(t->name, s.name, sizeof s.name))) continue;
        if (!n) {
            s.n = 0;
            *t = s;
        }
        __atomic_store_n(&t->n, n + 1, __ATOMIC_RELEASE);
        return;
    }
    p->spike_lost++;
}

void hv_proc_sample_all(HvMachine *m) {
    HvQos *q = &m->qos;
    uint64_t now = mach_absolute_time();
    /* Each sample stands for the time since the last round; after the kicker slept (every CPU idle), 10 ms at most. */
    uint64_t w = q->sampled_at ? now - q->sampled_at : 4 * 24000;
    if (w > 10 * 24000) w = 10 * 24000;
    q->sampled_at = now;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i] && __atomic_load_n(&m->percpu[i].active, __ATOMIC_RELAXED)) proc_sample(m->cpus[i], w);
    if (!q->win_start) q->win_start = now;
    if (now - q->win_start >= 24000000) { /* a second: publish its busiest foreground thread, start the next */
        uint64_t top = 0;
        for (int i = 0; i < 64; i++)
            if (q->thr[i].ticks > top) top = q->thr[i].ticks;
        uint64_t pm = top * 1000 / (now - q->win_start);
        __atomic_store_n(&q->top_pm, (uint32_t)(pm > 1000 ? 1000 : pm), __ATOMIC_RELAXED);
        memset(q->thr, 0, sizeof q->thr);
        q->win_start = now;
        uint64_t irqs = 0; /* and is the guest in an interrupt storm: then its CPUs note what they do */
        for (int i = 0; i < m->ncpus; i++) irqs += __atomic_load_n(&m->percpu[i].stats.interrupts, __ATOMIC_RELAXED);
        uint64_t rate = m->spike_at ? (irqs - m->spike_irqs) * 24000000 / (now - m->spike_at) : 0;
        m->spike_irqs = irqs, m->spike_at = now;
        __atomic_store_n(&m->spike, m->stats_interval && rate >= HV_SPIKE_IRQS ? (uint32_t)rate : 0, __ATOMIC_RELAXED);
    }
}

/* HID and touch callbacks can race. Keep the latest input deadline even if an older callback finishes last. */
void hv_qos_boost(HvQos *q, uint64_t now) {
    uint64_t until = now + q->hold;
    uint64_t was = __atomic_load_n(&q->input_until, __ATOMIC_RELAXED);
    while (was < until && !__atomic_compare_exchange_n(&q->input_until, &was, until, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (__atomic_load_n(&q->want, __ATOMIC_RELAXED) != HV_QOS_FAST || __atomic_load_n(&q->apply, __ATOMIC_RELAXED) != HV_QOS_FAST) {
        q->why = 0;
        __atomic_store_n(&q->want, HV_QOS_FAST, __ATOMIC_RELAXED);
        __atomic_store_n(&q->apply, HV_QOS_FAST, __ATOMIC_RELAXED);
    }
}

/* The snapshot restore, before the CPUs run: the start that follows is a restore's (grace_restored). An in-memory
   continue never comes here: its machine keeps the state it had. */
void hv_qos_restored(HvMachine *m) {
    m->qos.restored = 1;
}

/* A pointer move: with HV_EFFICIENCY_POINTER, the middle class at once if the CPUs are slow, and nothing more. */
void hv_qos_pointer(HvMachine *m) {
    if (!m->qos.on) return;
    if (!m->qos.pointer_class) {
        hv_qos_input(m);
        return;
    }
    __atomic_store_n(&m->qos.pointer_at, mach_absolute_time(), __ATOMIC_RELAXED);
    int slow = HV_QOS_SLOW;
    __atomic_compare_exchange_n(&m->qos.apply, &slow, HV_QOS_POINTER, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

/* A second VM in the same process can get reused malloc storage. Clearing
   every entry of these mostly unused tables up front costs hundreds of MiB
   per boot. Fresh anonymous mappings stay zero-filled on demand, even on a
   switch between macOS and Arch. These dimensions never change after init. */
static void *jit_table(size_t count, size_t width) {
    if (!count || count > SIZE_MAX / width) return NULL;
    void *p = mmap(NULL, count * width, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static void close_jit_table(void *p, size_t count, size_t width) {
    if (p) munmap(p, count * width);
}

static int init_rest(HvMachine *m) {
    const char *prefix = getenv("HV_VIMAGE_PROCS");
    for (int i = 0; prefix && *prefix && i < HV_VIMAGE_GROUPS; i++) {
        size_t n = strcspn(prefix, ",");
        if (!n || n >= sizeof m->vimage_procs[i]) break;
        memcpy(m->vimage_procs[i], prefix, n);
        prefix = prefix[n] ? prefix + n + 1 : NULL;
    }
    qos_init(m);
    pthread_mutex_init(&m->big_mu, NULL);
    pthread_cond_init(&m->big_cv, NULL);
    pthread_mutexattr_t ra;
    pthread_mutexattr_init(&ra);
    pthread_mutexattr_settype(&ra, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->dev_mu, &ra);
    pthread_mutexattr_destroy(&ra);
    pthread_mutex_init(&m->tr_mu, NULL);
    pthread_mutex_init(&m->stw_mu, NULL);
    pthread_cond_init(&m->stw_cv, NULL);
    pthread_mutex_init(&m->ahead_mu, NULL);
    pthread_cond_init(&m->ahead_cv, NULL);
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        pthread_mutex_init(&m->percpu[i].wake_mu, NULL);
        pthread_cond_init(&m->percpu[i].wake_cv, NULL);
        pthread_mutex_init(&m->percpu[i].req_mu, NULL);
    }
    m->locks_initialized = 1;
    /* The TLB layout (cpu.h): HV_TLBT from the environment here too, so the Mac tool and the tests can pick it. */
    hv_knob[HV_K_TLBT] = getenv("HV_TLBT") ? atoi(getenv("HV_TLBT")) : 1; /* table-major unless asked: 9-20% faster in 5 of 6 paired rounds of the mix */
    hv_tlb_tmajor = hv_knob[HV_K_TLBT] != 0;
    /* HV_MOVIMM=1: constants built in registers instead of loaded from the pool (translate.c put_lit). Off: no
       measured gain (Mac mix 24.1 s either way, 2026-11-08); the tests pass with it on (HV_MOVIMM=1 make test). */
    hv_knob[HV_K_MOVIMM] = getenv("HV_MOVIMM") ? atoi(getenv("HV_MOVIMM")) : 0;
    /* On unless asked: the Mac bench (2026-11-08) posted 130-400 raced remote drops/s with it against 710-1370
       without (most walks a drop met were of other pages), and the phone's login storm waits up to 24% of a CPU. */
    hv_knob[HV_K_WALKLOG] = getenv("HV_WALK_LOG") ? atoi(getenv("HV_WALK_LOG")) : 1;
    /* On unless asked: a loop's conditional branch back tests exit_req in the hot part instead of its exit
       doing so, which lets chaining take the guest's branch straight to the target block (one taken branch an
       iteration instead of two). Mac bench 2026-12-11, 25 rounds, median JIT/native: a two-instruction chained
       loop 2.02x -> 1.12x, a jump-table loop 1.09x -> 0.96x; nothing else moved (see the PR). HV_HOIST_CHECK=0
       turns it off, and HV_EXIT_CHECKS still overrides it either way. */
    hv_knob[HV_K_HOIST] = getenv("HV_HOIST_CHECK") ? atoi(getenv("HV_HOIST_CHECK")) : 1;
    /* On unless asked: a code change used to drop every CPU's whole branch cache (~100/s with JavaScriptCore's JIT
       on the Mac bench, 300-390K refills/s after); now only the page's targets (Mac 2026-11-09: resets 195 -> 2/s,
       a JIT check of 200 recompiled functions correct; bench times the same within noise). */
    hv_knob[HV_K_IJCPAGES] = getenv("HV_IJC_PAGES") ? atoi(getenv("HV_IJC_PAGES")) : 1;
    hv_knob[HV_K_DNSPROXY] = getenv("HV_DNS_PROXY") ? atoi(getenv("HV_DNS_PROXY")) : 1;
    hv_knob[HV_K_RANGEDROP] = getenv("HV_RANGE_DROP") ? atoi(getenv("HV_RANGE_DROP")) : 256;
    hv_knob[HV_K_SYNCWAIT] = getenv("HV_SYNC_WAIT") ? atoi(getenv("HV_SYNC_WAIT")) : 1;
    /* HV_TLB_FLUSH_ALL=1: a whole-TLB flush clears all four tables instead of the entries logged as filled (issue #75
       measured the logged clear ~2.4-2.9 s slower over a cold boot on a Mac; off until a device A/B says the same). */
    if (getenv("HV_TLB_FLUSH_ALL")) hv_knob[HV_K_FLUSHALL] = atoi(getenv("HV_TLB_FLUSH_ALL"));
    /* So the tests can run the translator these ways too (the iOS and --phone paths read them in knobs_init). */
    if (getenv("HV_SUPERBLOCKS")) hv_knob[HV_K_SUPERBLOCKS] = atoi(getenv("HV_SUPERBLOCKS"));
    if (getenv("HV_JIT_SEGMENTS")) hv_knob[HV_K_JITSEGS] = atoi(getenv("HV_JIT_SEGMENTS"));
    if (getenv("HV_GROUPS")) hv_knob[HV_K_GROUPS] = atoi(getenv("HV_GROUPS"));
    /* The exact check for an access in a page's last 15 bytes, in the access's out-of-line path (code size only):
       on the phone, Golden Gate's boot and login send 80-240K such accesses a second to the helper without it. It
       costs ~13% of the code (Mac 2026-11-09: 296-300 against 259-261 bytes a block), and the phone's code cache
       fills every 40-60 s: worth a phone A/B (HV_RECHECK 0 vs 1 over a login), not a Mac one (~7K such accesses/s). */
    hv_knob[HV_K_RECHECK] = getenv("HV_RECHECK") ? atoi(getenv("HV_RECHECK")) : 1;
    /* As many blocks as the region holds (a block is at least ~160 bytes of
       code), so the region filling, not this table, is what flushes; two
       chainable exits each at most. Untouched entries cost nothing. */
    size_t bytes = m->jit.capacity * sizeof(uint32_t);
    m->max_blocks = (uint32_t)(bytes / 160 < 4096 ? 4096 : bytes / 160);
    m->max_slots = m->max_blocks * 2;
    m->block_chunk = m->max_blocks >= (1u << 16) ? 4096u : 32u;
    m->nblock_chunks = m->max_blocks / m->block_chunk;
    m->blocks = jit_table(m->max_blocks, sizeof *m->blocks);
    if (!m->blocks) return -1;
    m->chunk_len = calloc(m->nblock_chunks ? m->nblock_chunks : 1, sizeof *m->chunk_len);
    m->chunk_seg = calloc(m->nblock_chunks ? m->nblock_chunks : 1, sizeof *m->chunk_seg);
    m->chunk_next = calloc(m->nblock_chunks ? m->nblock_chunks : 1, sizeof *m->chunk_next);
    if (!m->chunk_len || !m->chunk_seg || !m->chunk_next) return -1;
    hv_reset_block_chunks(m);
    m->stop_pc = ~0ull;
    m->stop_pc2 = ~0ull;
    m->chain = 1;
    m->slots = jit_table(m->max_slots, sizeof *m->slots);
    m->slot_site = jit_table(m->max_slots, sizeof *m->slot_site);
    m->slot_stub = jit_table(m->max_slots, sizeof *m->slot_stub);
    m->slot_cond = jit_table(m->max_slots, sizeof *m->slot_cond);
    m->slot_xa = jit_table(m->max_slots, sizeof *m->slot_xa);
    m->slot_xpa = jit_table(m->max_slots, sizeof *m->slot_xpa);
    m->slot_xnext = jit_table(m->max_slots, sizeof *m->slot_xnext);
    m->slot_xprev = jit_table(m->max_slots, sizeof *m->slot_xprev);
    m->slot_tseg = jit_table(m->max_slots, sizeof *m->slot_tseg);
    m->incoming_stride = (uint32_t)(((size_t)m->max_slots + 63) / 64);
    m->incoming_bits = jit_table((size_t)m->incoming_stride * HV_JIT_MAX_SEGS, sizeof *m->incoming_bits);
    m->slot_free = jit_table(m->max_slots, sizeof *m->slot_free);
    if (!m->slot_free) return -1;
    /* Reclaim 64 MiB at a time in the app's 1.5 GiB cache. Every guest CPU waits during an eviction. */
    if (!m->jit.owned && bytes == (1536ull << 20) && !getenv("HV_JIT_SEGMENTS"))
        hv_knob[HV_K_JITSEGS] = 24;
    /* HV_JIT_SEGMENTS: the code cache is a ring of this many segments (normally 8; 1: no ring, a full region drops
       everything). The boot of macOS 27 on a phone fills 1.5 GB in about three minutes and kept doing so: dropping
       it all meant translating the whole working set again each time. */
    hv_jit_ring(&m->jit, hv_knob[HV_K_JITSEGS] ? (uint32_t)hv_knob[HV_K_JITSEGS] : 8);
    if (!m->slots || !m->slot_site || !m->slot_stub || !m->slot_cond || !m->slot_xa || !m->slot_xpa ||
        !m->slot_xnext || !m->slot_xprev || !m->slot_tseg || !m->incoming_bits) return -1;
    for (int i = 0; i < HV_MAX_CPUS; i++) { /* untouched pages cost nothing, so every CPU gets its tables now */
        HvPerCpu *p = &m->percpu[i];
        p->ijc = jit_table(HV_IJC_TABLES, HV_IJC_TABLE_BYTES);
        p->ucode = jit_table(1u << HV_UCODE_BITS, sizeof *p->ucode);
        p->cid_chunks = jit_table(65536, sizeof *p->cid_chunks);
        if (!p->ijc || !p->ucode || !p->cid_chunks) return -1;
        for (int k = 0; k < HV_STASHES; k++) {
            p->stash[k].slot = calloc(HV_STASH_CAP, sizeof *p->stash[k].slot);
            p->stash[k].ent = calloc(HV_STASH_CAP, sizeof *p->stash[k].ent);
            if (!p->stash[k].slot || !p->stash[k].ent) return -1;
        }
    }
    return 0;
}

__thread HvCpu *hv_self;

void hv_dev_lock(HvMachine *m) {
    if (pthread_mutex_trylock(&m->dev_mu) == 0) return;
    uint64_t t0 = m->stats_interval ? mach_absolute_time() : 0;
    pthread_mutex_lock(&m->dev_mu);
    if (m->stats_interval) {
        m->stats.dev_waits++;
        m->stats.dev_wait_ticks += mach_absolute_time() - t0;
    }
}

void hv_dev_unlock(HvMachine *m) {
    pthread_mutex_unlock(&m->dev_mu);
}

static uint64_t post_locked_done(HvCpu *target, HvPerCpu *p) {
    uint64_t seq = __atomic_add_fetch(&p->req_seq, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&p->req_mu);
    __atomic_store_n(&target->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory"); /* a WFE waiting in place (wfe() in dispatch.c) sees it now */
    if (target->m->stats_interval) target->m->stats.kick_src[0]++;
    return seq;
}

uint64_t hv_cpu_post_tlbi(HvCpu *target, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint64_t xt) {
    HvPerCpu *p = target->pc_state;
    pthread_mutex_lock(&p->req_mu);
    if (p->nreq < sizeof p->req / sizeof p->req[0]) {
        p->req[p->nreq].op1 = op1, p->req[p->nreq].crn = crn, p->req[p->nreq].crm = crm, p->req[p->nreq].op2 = op2;
        p->req[p->nreq].xt = xt;
        p->nreq++;
    } else {
        p->req_flags |= HV_REQ_TLB_ALL; /* too many queued: drop everything instead */
    }
    return post_locked_done(target, p);
}

/* Code changed in a page whose blocks were cached as branch targets at VA page v (| 2), or v = 1: only the return
   predictions. Too many queued: the whole branch cache instead. */
uint64_t hv_cpu_post_ijc_page(HvCpu *target, uint64_t v) {
    HvPerCpu *p = target->pc_state;
    pthread_mutex_lock(&p->req_mu);
    if (p->nijc_page < sizeof p->ijc_page / sizeof p->ijc_page[0]) p->ijc_page[p->nijc_page++] = v;
    else p->req_flags |= HV_REQ_IJC_RESET;
    return post_locked_done(target, p);
}

uint64_t hv_cpu_post(HvCpu *target, uint32_t flags) {
    HvPerCpu *p = target->pc_state;
    pthread_mutex_lock(&p->req_mu);
    p->req_flags |= flags;
    return post_locked_done(target, p);
}

/* HV_SYNC_WAIT: a CPU waiting for another's acknowledgement sleeps (after a short spin) instead of
   spinning and yielding, so a host core is free for the CPU it waits on: the phone has two fast cores
   for three guest CPUs, the display and the app. The kernel's compare-and-wait on a 32-bit word. */
extern int __ulock_wait(uint32_t operation, void *addr, uint64_t value, uint32_t timeout_us);
extern int __ulock_wake(uint32_t operation, void *addr, uint64_t wake_value);
#define HV_UL_COMPARE_AND_WAIT 1u
#define HV_ULF_WAKE_ALL 0x100u
#define HV_ULF_NO_ERRNO 0x1000000u

/* Wake whoever sleeps on p's ack_seq (it moved, or p stopped using its TLB). */
static void ack_wake(HvPerCpu *p) {
    if (__atomic_load_n(&p->ack_waiters, __ATOMIC_SEQ_CST))
        __ulock_wake(HV_UL_COMPARE_AND_WAIT | HV_ULF_WAKE_ALL | HV_ULF_NO_ERRNO, &p->ack_seq, 0);
}

void hv_cpu_ack_wake(HvCpu *cpu) {
    if (cpu->pc_state) ack_wake(cpu->pc_state);
}

void hv_cpu_process_requests(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    uint64_t seq = __atomic_load_n(&p->req_seq, __ATOMIC_ACQUIRE);
    if (seq == __atomic_load_n(&p->ack_seq, __ATOMIC_RELAXED)) return;
    static __thread struct { uint32_t op1, crn, crm, op2; uint64_t xt; } q[64];
    static __thread uint64_t pages[16];
    pthread_mutex_lock(&p->req_mu);
    seq = p->req_seq;
    uint32_t flags = p->req_flags, n = p->nreq, npages = p->nijc_page;
    memcpy(q, p->req, n * sizeof q[0]);
    memcpy(pages, p->ijc_page, npages * sizeof pages[0]);
    p->req_flags = 0;
    p->nreq = 0;
    p->nijc_page = 0;
    pthread_mutex_unlock(&p->req_mu);
    if (flags & HV_REQ_TLB_ALL) {
        cpu->m->stats.flush_why[7]++;
        hv_tlb_flush(cpu);
    } else {
        for (uint32_t i = 0; i < n; i++) hv_tlbi_apply(cpu, q[i].op1, q[i].crn, q[i].crm, q[i].op2, q[i].xt);
    }
    if (flags & HV_REQ_IJC_RESET) {
        hv_ijc_reset(cpu, 0);
        hv_ijc_reset(cpu, 1);
    } else {
        for (uint32_t i = 0; i < npages; i++) hv_ijc_drop_code_page(cpu, pages[i]);
    }
    __atomic_store_n(&p->ack_seq, seq, __ATOMIC_RELEASE);
    ack_wake(p);
}

void hv_cpu_sync(HvCpu *self, HvCpu *target, uint64_t seq) {
    HvPerCpu *t = target->pc_state, *s = self ? self->pc_state : NULL;
    HvMachine *mm = target->m;
    uint64_t t0 = mm->stats_interval ? mach_absolute_time() : 0;
    if (s) {
        __atomic_store_n(&s->tlb_live, 0, __ATOMIC_SEQ_CST); /* others need not wait for this one meanwhile */
        ack_wake(s);
    }
    int sleep = hv_knob[HV_K_SYNCWAIT], probed = !t0, probed_long = !t0;
    if (s) __atomic_store_n(&s->phase, HV_PHASE_SYNC, __ATOMIC_RELAXED);
    for (uint32_t spins = 0;; spins++) {
        uint64_t ack = __atomic_load_n(&t->ack_seq, __ATOMIC_ACQUIRE);
        if (ack >= seq) break;
        if (!probed && !(spins & 63) && mach_absolute_time() - t0 >= 2400) { /* 100 us: what is it doing? */
            probed = 1;
            thread_basic_info_data_t ti;
            mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
            int on = !t->thread || (thread_info(t->thread, THREAD_BASIC_INFO, (thread_info_t)&ti, &cnt) == KERN_SUCCESS && ti.run_state == TH_STATE_RUNNING);
            mm->stats.sync_probe[on ? 1 : 0]++;
            if (__atomic_load_n(&t->walk_seq, __ATOMIC_RELAXED) & 1) mm->stats.sync_probe[2]++;
            if (__atomic_load_n(&t->ijc_seq, __ATOMIC_RELAXED) & 1) mm->stats.sync_probe[3]++;
        }
        if (probed && !probed_long && !(spins & 63) && mach_absolute_time() - t0 >= 24000) { /* 1 ms */
            probed_long = 1;
            thread_basic_info_data_t ti;
            mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
            int on = !t->thread || (thread_info(t->thread, THREAD_BASIC_INFO, (thread_info_t)&ti, &cnt) == KERN_SUCCESS && ti.run_state == TH_STATE_RUNNING);
            mm->stats.sync_phase[on ? __atomic_load_n(&t->phase, __ATOMIC_RELAXED) % 5 : 5]++;
        }
        if (!__atomic_load_n(&t->tlb_live, __ATOMIC_SEQ_CST)) break; /* parked: it does the work before it runs again */
        if (self) hv_cpu_process_requests(self);
        if (sleep && spins >= 64) {
            __atomic_add_fetch(&t->ack_waiters, 1, __ATOMIC_SEQ_CST);
            /* Asleep until ack_seq's low word moves or 100 us pass (a missed wake costs no more than that). */
            if (__atomic_load_n(&t->ack_seq, __ATOMIC_SEQ_CST) == ack && __atomic_load_n(&t->tlb_live, __ATOMIC_SEQ_CST))
                __ulock_wait(HV_UL_COMPARE_AND_WAIT | HV_ULF_NO_ERRNO, &t->ack_seq, (uint32_t)ack, 100);
            __atomic_sub_fetch(&t->ack_waiters, 1, __ATOMIC_SEQ_CST);
        } else if (spins > 200) {
            sched_yield();
        }
    }
    if (s) {
        __atomic_store_n(&s->tlb_live, 1, __ATOMIC_SEQ_CST);
        hv_cpu_process_requests(self); /* anything that came in while we were not live */
        __atomic_store_n(&s->phase, HV_PHASE_HELPER, __ATOMIC_RELAXED); /* TLBIs are waited for from a helper */
    }
    if (mm->stats_interval) {
        uint64_t dt = mach_absolute_time() - t0;
        int b = dt < 240 ? 0 : dt < 2400 ? 1 : dt < 24000 ? 2 : 3; /* 24 MHz ticks */
        mm->stats.syncs++;
        mm->stats.sync_ticks += dt;
        mm->stats.sync_len[b]++;
        mm->stats.sync_len_ticks[b] += dt;
    }
}

void hv_big_lock(HvMachine *m) {
    if (!m->big_lock_on) return;
    pthread_mutex_lock(&m->big_mu);
    uint64_t me = m->big_next++;
    while (m->big_serving != me) pthread_cond_wait(&m->big_cv, &m->big_mu);
    pthread_mutex_unlock(&m->big_mu);
}

void hv_big_unlock(HvMachine *m) {
    if (!m->big_lock_on) return;
    pthread_mutex_lock(&m->big_mu);
    m->big_serving++;
    pthread_cond_broadcast(&m->big_cv);
    pthread_mutex_unlock(&m->big_mu);
}

void hv_big_yield(HvMachine *m) {
    if (!m->big_lock_on) return;
    pthread_mutex_lock(&m->big_mu);
    int waiting = m->big_next - m->big_serving > 1;
    pthread_mutex_unlock(&m->big_mu);
    if (!waiting) return;
    hv_big_unlock(m);
    hv_big_lock(m);
}

/* Make cpu leave its block at its next checked exit (and end an in-place WFE wait). */
void hv_cpu_kick(HvCpu *cpu) {
    __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory");
}

/* Return tables: nothing to return to. A tag is never 0: salts are not, and no VA has their bits. */
void hv_ret_clear(HvCpu *cpu) {
    memset(cpu->ret_tab, 0, sizeof cpu->ret_tab);
    cpu->ret_salt[0] = cpu->ret_salt[1] = 1ull << 48;
}

/* Most wakes find the CPU running, and exit_req is all it needs: the lock and the signal are only
   for one asleep on wake_cv. The sleeper marks itself before it looks at wake_pending, and this
   sets wake_pending before it looks at the mark (both sequentially consistent), so one of the two
   always sees the other. A CPU waking itself (its own timer's line, raised at its tick) is running,
   and leaves no wake_pending behind to end its next WFI at once. */
void hv_cpu_wake(HvCpu *cpu) {
    __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory");
    if (cpu->m->stats_interval) cpu->m->stats.kick_src[1]++;
    if (cpu == hv_self) return;
    HvPerCpu *p = cpu->pc_state;
    __atomic_store_n(&p->wake_pending, 1, __ATOMIC_SEQ_CST);
    int asleep = __atomic_load_n(&p->sleeping, __ATOMIC_SEQ_CST);
    if (!asleep) return;
    if (asleep == HV_SLEEP_ADDRESS) {
        /* Waking before it is in the kernel's wait is fine: the wait only sleeps while wake_pending is still 0. */
        if (__builtin_available(macOS 14.4, iOS 17.4, *))
            os_sync_wake_by_address_any(&p->wake_pending, sizeof p->wake_pending, OS_SYNC_WAKE_BY_ADDRESS_NONE);
        return;
    }
    pthread_mutex_lock(&p->wake_mu);
    pthread_cond_signal(&p->wake_cv);
    pthread_mutex_unlock(&p->wake_mu);
}

int hv_wfi_on_address(void) {
    static int on = -1;
    if (on < 0) {
        int ok = 0;
        if (__builtin_available(macOS 14.4, iOS 17.4, *)) ok = !getenv("HV_WFI_CONDVAR");
        on = ok;
    }
    return on;
}

/* At most ticks (24 MHz) asleep, until hv_cpu_wake sets wake_pending; the caller has set sleeping to HV_SLEEP_ADDRESS
   and seen wake_pending clear. */
void hv_wfi_sleep_on_address(HvPerCpu *p, uint64_t ticks) {
    if (__builtin_available(macOS 14.4, iOS 17.4, *))
        os_sync_wait_on_address_with_timeout(&p->wake_pending, 0, sizeof p->wake_pending, OS_SYNC_WAIT_ON_ADDRESS_NONE,
                                             OS_CLOCK_MACH_ABSOLUTE_TIME, ticks * 125 / 3);
}

void hv_machine_kick_all(HvMachine *m) {
    if (m->stats_interval) m->stats.kick_src[2]++;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) __atomic_store_n(&m->cpus[i]->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory");
}

void hv_machine_halt(HvMachine *m, enum HvHaltReason reason) {
    for (int i = 0; i < m->ncpus; i++) if (m->cpus[i]) {
        /* CPU_ON resets a parked CPU under this lock. It must not erase a
           terminal halt while another CPU is shutting the machine down. */
        HvPerCpu *p = m->cpus[i]->pc_state;
        pthread_mutex_lock(&p->wake_mu);
        int running = HV_HALT_NONE;
        atomic_compare_exchange_strong(&m->cpus[i]->halted, &running, reason);
        pthread_mutex_unlock(&p->wake_mu);
    }
    /* CPU_OFF sleeps on wake_cv without a timeout. exit_req/SEV alone only
       interrupts translated code and cannot release that condition wait. */
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) hv_cpu_wake(m->cpus[i]);
}

/* Device work is for CPU 0, which polls the devices. */
void hv_machine_wake(HvMachine *m) {
    if (m->stats_interval) m->stats.kick_src[3]++;
    if (m->cpu) hv_cpu_wake(m->cpu);
}

void hv_machine_jump_counter(HvMachine *m, uint64_t ticks) {
    __atomic_fetch_add(&m->counter_jump, ticks, __ATOMIC_SEQ_CST);
    int none = 0; /* a flush already asked for stops them too */
    __atomic_compare_exchange_n(&m->flush_pending, &none, HV_FLUSH_STOP, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) hv_cpu_wake(m->cpus[i]);
}

void hv_stats_total(const HvMachine *m, HvStats *out) {
    _Static_assert(sizeof(HvStats) % sizeof(uint64_t) == 0, "HvStats is all counters");
    *out = m->stats;
    uint64_t *sum = (uint64_t *)out;
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        const uint64_t *own = (const uint64_t *)&m->percpu[i].stats;
        for (size_t k = 0; k < sizeof(HvStats) / sizeof(uint64_t); k++) sum[k] += __atomic_load_n(&own[k], __ATOMIC_RELAXED);
    }
    /* Keyed by address, not counts: only the machine's copy has them. */
    memcpy(out->small_at, m->stats.small_at, sizeof out->small_at);
    memcpy(out->flush_pc, m->stats.flush_pc, sizeof out->flush_pc);
}

uint64_t hv_stats_blocks(const HvMachine *m) {
    uint64_t n = m->stats.blocks;
    for (int i = 0; i < HV_MAX_CPUS; i++) n += __atomic_load_n(&m->percpu[i].stats.blocks, __ATOMIC_RELAXED);
    return n;
}

void hv_machine_free(HvMachine *m) {
    hv_evict_ahead_stop(m); /* it reads the tables freed below */
    hv_jit_region_close(&m->jit);
    for (int i = 0; i < m->nram; i++) {
        free(m->ram[i].code_pages);
        free(m->ram[i].page_gen);
        free(m->ram[i].whint);
        free(m->ram[i].ijc_va);
        free(m->ram[i].xhead);
    }
    close_jit_table(m->blocks, m->max_blocks, sizeof *m->blocks);
    free(m->chunk_len);
    free(m->chunk_seg);
    free(m->chunk_next);
    for (int i = 0; i < HV_JIT_MAX_SEGS; i++) free(m->seg_slots[i]);
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        /* hv_run keeps a thread send right for statistics; CPU workers have ended. */
        if (m->percpu[i].thread) mach_port_deallocate(mach_task_self(), m->percpu[i].thread);
        close_jit_table(m->percpu[i].ijc, HV_IJC_TABLES, HV_IJC_TABLE_BYTES);
        close_jit_table(m->percpu[i].ucode, 1u << HV_UCODE_BITS, sizeof *m->percpu[i].ucode);
        close_jit_table(m->percpu[i].cid_chunks, 65536, sizeof *m->percpu[i].cid_chunks);
        free(m->percpu[i].reg_hist);
        m->percpu[i].reg_hist = NULL;
        free(m->percpu[i].reg_sites);
        m->percpu[i].reg_sites = NULL;
        free(m->percpu[i].procs);
        m->percpu[i].procs = NULL;
        free(m->percpu[i].spike);
        m->percpu[i].spike = NULL;
        for (int k = 0; k < HV_STASHES; k++) {
            free(m->percpu[i].stash[k].slot);
            free(m->percpu[i].stash[k].ent);
        }
        if (m->locks_initialized) {
            pthread_mutex_destroy(&m->percpu[i].wake_mu);
            pthread_cond_destroy(&m->percpu[i].wake_cv);
            pthread_mutex_destroy(&m->percpu[i].req_mu);
        }
    }
    close_jit_table(m->slots, m->max_slots, sizeof *m->slots);
    close_jit_table(m->slot_site, m->max_slots, sizeof *m->slot_site);
    close_jit_table(m->slot_stub, m->max_slots, sizeof *m->slot_stub);
    close_jit_table(m->slot_cond, m->max_slots, sizeof *m->slot_cond);
    close_jit_table(m->slot_xa, m->max_slots, sizeof *m->slot_xa);
    close_jit_table(m->slot_xpa, m->max_slots, sizeof *m->slot_xpa);
    close_jit_table(m->slot_xnext, m->max_slots, sizeof *m->slot_xnext);
    close_jit_table(m->slot_xprev, m->max_slots, sizeof *m->slot_xprev);
    close_jit_table(m->slot_tseg, m->max_slots, sizeof *m->slot_tseg);
    close_jit_table(m->incoming_bits, (size_t)m->incoming_stride * HV_JIT_MAX_SEGS, sizeof *m->incoming_bits);
    close_jit_table(m->slot_free, m->max_slots, sizeof *m->slot_free);
    if (m->locks_initialized) {
        pthread_mutex_destroy(&m->big_mu);
        pthread_cond_destroy(&m->big_cv);
        pthread_mutex_destroy(&m->dev_mu);
        pthread_mutex_destroy(&m->tr_mu);
        pthread_mutex_destroy(&m->stw_mu);
        pthread_cond_destroy(&m->stw_cv);
        pthread_mutex_destroy(&m->ahead_mu);
        pthread_cond_destroy(&m->ahead_cv);
    }
    memset(m, 0, sizeof *m);
}

int hv_machine_add_ram(HvMachine *m, uint64_t pa, uint64_t size, void *host, int readonly) {
    if (m->nram == HV_MAX_RAM) return -1;
    HvRam *r = &m->ram[m->nram++];
    r->pa = pa;
    r->size = size;
    r->host = host;
    r->readonly = readonly;
    size_t pages = (size + (1u << HV_TLB_PAGE_BITS) - 1) >> HV_TLB_PAGE_BITS;
    r->pages_log2 = 0;
    while ((1ull << r->pages_log2) < pages) r->pages_log2++;
    /* A power of two, so translated code bounds-checks a page index with one shift (IC IVAU). */
    r->code_pages = calloc((size_t)1 << r->pages_log2, 1);
    if (!m->main_ram || size > m->main_ram->size) m->main_ram = r;
    r->page_gen = calloc(pages, sizeof *r->page_gen);
    r->npages = pages;
    r->whint = calloc(pages * HV_MAX_CPUS, sizeof *r->whint);
    r->ijc_va = calloc(pages, sizeof *r->ijc_va);
    r->xhead = calloc(pages, sizeof *r->xhead);
    return r->code_pages && r->page_gen && r->whint && r->ijc_va && r->xhead ? 0 : -1;
}

int hv_machine_add_mmio(HvMachine *m, uint64_t pa, uint64_t size, void *opaque,
                        uint64_t (*read)(void *, uint64_t, unsigned),
                        void (*write)(void *, uint64_t, uint64_t, unsigned), const char *name) {
    if (m->nmmio == HV_MAX_MMIO) return -1;
    m->mmio[m->nmmio++] = (HvMmio){pa, size, opaque, read, write, name, 0};
    return 0;
}

HvRam *hv_ram_lookup(HvMachine *m, uint64_t pa) {
    for (int i = 0; i < m->nram; i++) {
        HvRam *r = &m->ram[i];
        if (pa - r->pa < r->size) return r;
    }
    return NULL;
}

void hv_reset_block_chunks(HvMachine *m) {
    for (uint32_t c = 0; c < m->nblock_chunks; c++) {
        m->chunk_len[c] = 0;
        m->chunk_seg[c] = 0;
        m->chunk_next[c] = c + 1u < m->nblock_chunks ? c + 1u : ~0u;
    }
    m->free_chunk_head = m->nblock_chunks ? 0u : ~0u;
    for (int i = 0; i < HV_JIT_MAX_SEGS; i++) m->seg_chunk_head[i] = m->seg_chunk_tail[i] = ~0u;
}

HvBlock *hv_block_at(HvMachine *m, const uint32_t *pc) {
    /* Blocks are placed into fixed chunks per JIT segment: scan only the segment containing pc. */
    if (!m->nblocks || !pc || pc < m->jit.base) return NULL;
    uint32_t seg = hv_jit_seg_of(m, pc);
    HvBlock *best = NULL;
    for (uint32_t c = m->seg_chunk_head[seg]; c != ~0u && c < m->nblock_chunks; c = m->chunk_next[c]) {
        uint32_t len = m->chunk_len[c];
        if (!len) continue;
        if (len > m->block_chunk) len = m->block_chunk;
        HvBlock *arr = &m->blocks[(size_t)c * m->block_chunk];
        if (arr[0].code && arr[0].code > pc && (size_t)(arr[0].code - pc) > (1u << 18)) continue;
        uint32_t lo = 0, hi = len - 1u;
        while (lo < hi) {
            uint32_t mid = (lo + hi + 1u) / 2u;
            if (arr[mid].code && arr[mid].code <= pc) lo = mid;
            else hi = mid - 1u;
        }
        if (arr[lo].code && arr[lo].code <= pc && (!best || arr[lo].code > best->code)) best = &arr[lo];
    }
    return best;
}

uint32_t *hv_smc_counts;
uint64_t *hv_smc_last;
uint64_t hv_smc_pages, hv_smc_cpu, hv_smc_dma;

void hv_invalidate_code(HvMachine *m, uint64_t pa) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (!r) return;
    uint64_t pg = (pa - r->pa) >> HV_TLB_PAGE_BITS;
    if (!r->code_pages[pg]) return;
    /* Blocks remember the generation they were made under; a stale one is
       retranslated the next time it is looked up. The block running now may
       finish with the old code, as it would with a real instruction pipeline. */
    r->code_pages[pg] = 0;
    __atomic_add_fetch(&r->page_gen[pg], 1, __ATOMIC_SEQ_CST);
    m->stats.flush_smc++;
    if (hv_smc_counts && pg < hv_smc_pages) {
        hv_smc_counts[pg]++;
        uint64_t caller = hv_self ? hv_self->pc : 0;
        hv_smc_last[pg] = caller;
        if (hv_self) hv_smc_cpu++;
        else hv_smc_dma++;
    }
    /* Exits from other pages chained into the stale blocks go back to their stub
       (whose next chain finds the new translation). Under the translation lock,
       as chaining them is: one that saw the old generation is done by now. */
    pthread_mutex_lock(&m->tr_mu);
    for (uint32_t k = r->xhead[pg]; k;) {
        uint32_t idx = k - 1;
        k = m->slot_xnext[idx];
        m->slot_xnext[idx] = 0;
        m->slot_xprev[idx] = 0;
        m->slot_xpa[idx] = 0;
        if (m->slot_tseg[idx]) hv_slot_target_remove(m, idx);
        __atomic_store_n(&m->slots[idx], 0, __ATOMIC_RELEASE);
        uint32_t *site = hv_slot_dec(m, m->slot_site[idx]);
        if (site) {
            uint32_t insn = 0x14000000u | (uint32_t)((hv_slot_dec(m, m->slot_stub[idx]) - site) & 0x3ffffff); /* back to its stub */
            hv_jit_write(&m->jit, site, &insn, 4);
            hv_jit_finish(&m->jit, site, 1);
        }
        m->nxchained--;
    }
    r->xhead[pg] = 0;
    pthread_mutex_unlock(&m->tr_mu);
    /* The indirect-branch cache may lead into the stale blocks: drop those entries (or, without HV_IJC_PAGES, the
       whole cache), here at once and on the other CPUs before they next leave a block (their cache lookups and
       chained exits check exit_req first). Which entries: the page's blocks were cached under one VA page (ijc_va,
       read after the generation went up; a fill notes its page before checking the generation, see
       hv_ijc_fill_checked), so only that page's; under none, only the return predictions go; under several, all. */
    uint64_t v = __atomic_exchange_n(&r->ijc_va[pg], 0, __ATOMIC_SEQ_CST);
    if (!hv_knob[HV_K_IJCPAGES]) v = ~0ull;
    if (m->stats_interval) m->stats.code_ijc[!v ? 0 : v == ~0ull ? 2 : 1]++;
    if (!v) v = 1;
    for (int i = 0; i < m->ncpus; i++) {
        HvCpu *c = m->cpus[i];
        if (!c) continue;
        /* Only a CPU may reset its own cache; from any other thread (a device,
           or no CPU running yet) it is a request, or a running CPU could read a
           half-written entry and jump into the wrong code. */
        if (c == hv_self) {
            if (v == ~0ull) {
                hv_ijc_reset(c, 0);
                hv_ijc_reset(c, 1);
            } else {
                hv_ijc_drop_code_page(c, v);
            }
        } else if (v == ~0ull) {
            hv_cpu_post(c, HV_REQ_IJC_RESET);
        } else {
            hv_cpu_post_ijc_page(c, v);
        }
    }
    m->stats.reset_why[4]++;
    /* Make a running chain leave (chains stay patched: see chain() in dispatch.c). */
    hv_machine_kick_all(m);
}

void hv_dma_written(HvMachine *m, uint64_t pa, uint64_t len) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (!r || !len || pa + len - r->pa > r->size) return;
    uint64_t first = (pa - r->pa) >> HV_TLB_PAGE_BITS, last = (pa + len - 1 - r->pa) >> HV_TLB_PAGE_BITS;
    for (uint64_t pg = first; pg <= last; pg++)
        if (__atomic_load_n(&r->code_pages[pg], __ATOMIC_ACQUIRE)) hv_invalidate_code(m, r->pa + (pg << HV_TLB_PAGE_BITS));
}

HvMmio *hv_mmio_lookup(HvMachine *m, uint64_t pa) {
    for (int i = 0; i < m->nmmio; i++) {
        HvMmio *d = &m->mmio[i];
        if (pa - d->pa < d->size) return d;
    }
    return NULL;
}

void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t len) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (!r || pa + len - r->pa > r->size) return NULL;
    return r->host + (pa - r->pa);
}

/* MMIO is accessed in naturally sized pieces of at most 8 bytes. */
int hv_phys_read(HvMachine *m, uint64_t pa, void *buf, unsigned len) {
    void *p = hv_phys_ptr(m, pa, len);
    if (p) {
        memcpy(buf, p, len);
        return 0;
    }
    HvMmio *d = hv_mmio_lookup(m, pa);
    if (!d || len > 8) return -1;
    if (!d->self_locked) hv_dev_lock(m);
    uint64_t v = d->read ? d->read(d->opaque, pa - d->pa, len) : 0;
    if (!d->self_locked) hv_dev_unlock(m);
    memcpy(buf, &v, len);
    if (m->log >= 3)
        fprintf(stderr, "mmio read  %s+%llx size %u = %llx pc %llx\n", d->name, (unsigned long long)(pa - d->pa), len,
                (unsigned long long)v, (unsigned long long)m->access_pc);
    return 0;
}

int hv_phys_write(HvMachine *m, uint64_t pa, const void *buf, unsigned len) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (r && pa + len - r->pa <= r->size) {
        if (r->readonly) return 0; /* ROM: writes are ignored */
        uint64_t off = pa - r->pa;
        uint64_t first = off >> HV_TLB_PAGE_BITS, last = (off + len - 1) >> HV_TLB_PAGE_BITS;
        for (uint64_t pg = first; pg <= last; pg++)
            if (r->code_pages[pg]) hv_invalidate_code(m, r->pa + (pg << HV_TLB_PAGE_BITS)); /* a write to code */
        if (m->watch_pa && m->watch_pa - pa < len) {
            uint64_t v = 0;
            memcpy(&v, (const uint8_t *)buf + (m->watch_pa - pa), len - (m->watch_pa - pa) < 8 ? len - (m->watch_pa - pa) : 8);
            fprintf(stderr, "hengevm: watch: write to pa %llx = %llx (%u bytes at pa %llx) by pc %llx\n",
                    (unsigned long long)m->watch_pa, (unsigned long long)v, len, (unsigned long long)pa,
                    (unsigned long long)m->access_pc);
        }
        memcpy(r->host + off, buf, len);
        return 0;
    }
    HvMmio *d = hv_mmio_lookup(m, pa);
    if (!d || len > 8) return -1;
    uint64_t v = 0;
    memcpy(&v, buf, len);
    if (m->log >= 3)
        fprintf(stderr, "mmio write %s+%llx size %u = %llx pc %llx\n", d->name, (unsigned long long)(pa - d->pa), len,
                (unsigned long long)v, (unsigned long long)m->access_pc);
    if (!d->self_locked) hv_dev_lock(m);
    if (d->write) d->write(d->opaque, pa - d->pa, v, len);
    if (!d->self_locked) hv_dev_unlock(m);
    return 0;
}

void hv_cpu_reset(HvCpu *cpu, HvMachine *m) {
    hv_cpu_reset_index(cpu, m, 0);
}

void hv_cpu_reset_index(HvCpu *cpu, HvMachine *m, uint32_t index) {
    /* Everything but m and pc_state: other CPUs' TLBIs read those of a CPU
       being started (PSCI CPU_ON) at any time. */
    _Static_assert(offsetof(HvCpu, m) < offsetof(HvCpu, pc_state), "HvCpu layout");
    size_t a = offsetof(HvCpu, m), b = offsetof(HvCpu, pc_state);
    memset(cpu, 0, a);
    memset((char *)cpu + a + sizeof cpu->m, 0, b - a - sizeof cpu->m);
    memset((char *)cpu + b + sizeof cpu->pc_state, 0, sizeof *cpu - b - sizeof cpu->pc_state);
    cpu->m = m;
    cpu->index = index;
    cpu->cntvoff = m->cntvoff;
    cpu->pc_state = &m->percpu[index];
    m->cpus[index] = cpu;
    if (m->ncpus <= (int)index) m->ncpus = (int)index + 1;
    if (index == 0) m->cpu = cpu;
    HvPerCpu *p = cpu->pc_state;
    p->isr_pending = 0;
    p->isr_last_spin = 0;
    /* Ids start over, so entries tagged with the old ones must go. */
    for (int t = 0; t < HV_IJC_TABLES; t++)
        if (p->ijc_tables_used >> t & 1) memset(p->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8), 0, HV_IJC_TABLE_BYTES);
    p->ijc_tables_used = 0;
    memset(p->ijc_keyed, 0, sizeof p->ijc_keyed);
    p->ijc_keyed_count = 0;
    memset(p->ijc_pages, 0, sizeof p->ijc_pages);
    memset(p->ijc_hint, 0, sizeof p->ijc_hint);
    memset(p->jc, 0, sizeof p->jc);
    cpu->ijc = (uint64_t)(uintptr_t)p->ijc;
    cpu->lines_ptr = (uint64_t)(uintptr_t)&p->irq_line;
    for (int t = 0; t < HV_IJC_TABLES; t++) cpu->ijc_tab[t] = (uint64_t)(uintptr_t)(p->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8));
    hv_ret_clear(cpu);
    cpu->next_cid = 1;
    cpu->kernel_gen = 1;
    cpu->ijc_salt[1] = 1ull << 48; /* tags of an all-zero table never match */
    hv_ijc_switch(cpu);
    cpu->exit_routine = (uint64_t)hv_exit;
    cpu->helper_routine = (uint64_t)hv_helper_entry;
    cpu->helper_thunk = (uint64_t)hv_helper_thunk;
    cpu->chain_thunk = (uint64_t)hv_chain_thunk;
    cpu->ijc_thunk = (uint64_t)hv_ijc_thunk;
    cpu->xjump_thunk = (uint64_t)(hv_xjump_call ? hv_xjump_call_thunk : hv_xjump_thunk);
    cpu->el = 1;
    cpu->spsel = 1;
    cpu->daif = HV_PSTATE_DAIF;
    cpu->excl_addr = ~0ull;
    /* Architectural reset value has the MMU and caches off; RES1 bits set. */
    cpu->sctlr_el1 = 0x30d00980; /* RES1 bits, and ITD and SED, which read as 1 without AArch32 at EL0 */
    cpu->nkernel_fills = HV_KERNEL_FILLS + 1; /* nothing is logged yet: make every entry invalid */
    hv_tlb_flush(cpu);
}
