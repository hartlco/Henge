#ifndef HENGEVM_MACHINE_H
#define HENGEVM_MACHINE_H

#include <pthread.h>
#include <stdint.h>

#include "cpu.h"
#include "jit_region.h"

/* Henge's Mac FUSE_SETATTR extension. In the three reserved 32-bit words:
   creation seconds (low, high), nanoseconds. */
#define HV_FATTR_BIRTHTIME (1u << 31)

/* Guest physical memory: RAM regions backed by host memory, and MMIO regions
   handled by device callbacks. The fast path only ever sees RAM. */
typedef struct HvRam {
    uint64_t pa, size;
    uint8_t *host;
    int readonly;
    uint8_t *code_pages; /* one byte per 16 KB page: a translated block came from here (2^pages_log2 of them) */
    uint32_t pages_log2;
    uint32_t *page_gen;  /* per page: bumped to invalidate the blocks translated from it */
    /* Per page and CPU: up to three TLB entries (slot << 2 | table, plus 1;
       16 bits each) that mapped the page writable, or HV_WHINT_MANY when there
       were more. When the page becomes code only those are dropped, not a whole
       TLB scanned. */
    uint64_t *whint;     /* CPU-major: whint[cpu * npages + page], so CPUs filling the same pages write their own lines */
    /* Per page: the VA page (| 2) its blocks have been cached as branch targets under since its code last changed;
       0 none, ~0 more than one. So a code change drops just those cached targets (hv_invalidate_code). */
    uint64_t *ijc_va;
    /* Per page: the exits from other pages chained into it (a slot + 1, 0 none), listed through HvMachine.slot_xnext,
       so its code changing unchains just those (it scanned every such exit, under the translation lock: 2.3% of the
       phone's busy time at a login, and the other CPUs waited for the lock). */
    uint32_t *xhead;
    size_t npages;
} HvRam;

typedef struct HvMmio {
    uint64_t pa, size;
    void *opaque;
    uint64_t (*read)(void *opaque, uint64_t off, unsigned size);
    void (*write)(void *opaque, uint64_t off, uint64_t val, unsigned size);
    const char *name;
    int self_locked;     /* the device takes its own lock (the GIC): no device lock around it */
} HvMmio;

typedef struct HvBlock {
    uint64_t va, pa;
    struct HvBlock *next;
    uint32_t *code;
    struct HvRam *ram;   /* where its page lives, for a quick staleness check */
    uint64_t pg;
    uint32_t gen;        /* page_gen of its page when translated */
    uint32_t jit_gen;    /* full flushes when it was made */
    uint32_t hash_prev;  /* previous block index + 1 in this bucket, or 0 at the head */
    uint16_t flags;      /* HV_BLOCK_* state the translation depends on */
    uint8_t ninsns;
    uint8_t maker;       /* the CPU that translated it (index + 1; 0: not a CPU, as in tests) */
} HvBlock;

#define HV_BLOCK_EL1   1u        /* translated for EL1 (selects tlb[1]) */
#define HV_BLOCK_FPOFF 2u        /* CPACR_EL1.FPEN traps FP/SIMD at this EL */
#define HV_BLOCK_SPX   4u        /* EL1 with SPSel = 1 (SP_EL1 in use, SP_EL0 banked) */
#define HV_BLOCK_PAN   8u        /* EL1 with PSTATE.PAN set (selects TLB table 2) */

#define HV_MAX_RAM 8
#define HV_MAX_MMIO 48
#define HV_BLOCK_HASH (1 << 21) /* one bucket per block: chains are walked on every front-cache miss */
#define HV_JC_BITS 16
#define HV_MAX_BLOCKS (3 << 20) /* a macOS boot runs well over a million distinct blocks; a full flush retranslates them all */
#define HV_PROF_RING (1 << 16)
#define HV_MAX_SLOTS (6 << 20)  /* chainable exits: about two per block */
#define HV_FLUSH_EVICT 2        /* flush_pending: the code cache is full; taking back its oldest segment will do */
#define HV_FLUSH_STOP 3         /* flush_pending: the CPUs only have to stop together, for counter_jump */

typedef struct HvNativeStats {
    uint64_t calls, handled, bytes, copied, unsupported, unmapped, interrupted, failed, ticks, zlib_ticks;
} HvNativeStats;

/* Observations at vImage entry, before guest execution. */
#define HV_VIMAGE_GROUPS 12
typedef struct HvVImageStats {
    uint64_t calls, queries, unreadable, tiny, medium, large, pixels, rows, in_place, scratch;
    uint64_t wide, repeat, same_src, same_dst, next_src, next_dst, both_next, both_prev, strips16;
    uint64_t formats, infos, bad_format;
} HvVImageStats;

/* Private to one vCPU. Never dereference a remembered address. */
typedef struct {
    uint64_t epoch, ttbr, thread, caller, converter, flags, width, src_stride, dst_stride;
} HvVImageKey;

typedef struct {
    HvVImageKey key;
    uint64_t src, dst, run;
    unsigned samples[1 + HV_VIMAGE_GROUPS];
} HvVImageHistory;

/* Counters for --stats: where the time goes. */
typedef struct HvStats {
    uint64_t blocks, translations, block_flushes;
    uint64_t evictions, evict_ticks, evict_blocks, evict_unchained; /* code-cache segments taken back, host ticks it took, blocks dropped, chained exits undone */
    uint64_t evict_slot_only; /* surviving exits unchained by clearing the slot alone */
    uint64_t evict_phase[3];  /* of those ticks: caches, blocks and hash; the slots; the instruction-cache lines */
    uint64_t evict_faults;    /* page faults in the process while evicting (the other CPUs are parked): pages that had
                                 to come back, or be mapped again, for the branches rewritten */
    uint64_t evict_phase_faults[2];  /* of evict_faults: in phase 0 (caches, blocks and hash), in phase 1 (the slots) */
    uint64_t evict_ahead, evict_ahead_ticks, evict_ahead_faults; /* the same done ahead, on its own thread: times, ticks, faults */
    uint64_t evict_warm_ticks, evict_warm_faults; /* reading those pages back first, with the other CPUs running on
                                                     (evict_warm): host ticks, and the process's page faults meanwhile */
    uint64_t flush_smc, flush_ic, flush_full;  /* why translations were dropped */
    uint64_t chained, ijc_fills, ijc_resets;
    uint64_t xchained;
    uint64_t kick_src[5];     /* exit_req set by: a request (TLBI), hv_cpu_wake, kick_all, hv_machine_wake, the CPU itself */        /* of them, exits to another page (TLB-checked) */
    uint64_t syncs, sync_ticks;        /* TLBI acks waited for, and host ticks spent waiting */
    uint64_t sync_len[4], sync_len_ticks[4]; /* those waits by length: under 10 us, 100 us, 1 ms, longer */
    uint64_t sync_probe[4];            /* a wait 100 us long looks at the other CPU: thread off a core, on one, mid walk, mid cache fill */
    uint64_t sync_phase[6];            /* a wait 1 ms long: the other CPU running (guest code or dispatcher), translating, in a helper,
                                          waiting for acks itself, at the flush barrier; or its thread off a core */
    uint64_t dev_waits, dev_wait_ticks; /* device lock taken while another CPU held it */
    uint64_t tr_waits, tr_wait_ticks;   /* translation lock likewise */
    uint64_t words_inline, words_ool, words_pool; /* translated code size by part */
    uint64_t refills;
    uint64_t ijc_light;       /* branch-cache misses resolved without the dispatcher (hv_ijc_resolve) */         /* TLB misses filled by the light path (hv_tlb_refill) */
    uint64_t stash_saves, stash_hits, stash_entries; /* user TLB entries kept across process switches */
    uint64_t code_protects;   /* pages that became code (every CPU's TLB scanned for writable entries) */
    uint64_t tlb_miss_kind[4]; /* TLB misses: EL0 empty, EL0 other page there, EL1 empty, EL1 other page there */
    uint64_t stash_stale;     /* process switches that found the stash dropped by a TLBI meanwhile */
    uint64_t slow_why[6];
    uint64_t small_pages;     /* of the TLB misses above: the guest maps the page with a granule under 16 KB (4 KB), which the TLB cannot hold */
    struct { uint64_t mb, n; } small_at[8]; /* where (VA >> 20, bit 0 = EL1) the first 8 such regions were */     /* slow accesses by cause: MMIO, code-page write, page end, TLB miss, other, TLB entry there but mismatched */
    uint64_t slow_kind[12];   /* hv_mem_emulate calls by HV_MEM_* kind */
    uint64_t light_kind[4];
    uint64_t light_fail[4];
    uint64_t light_walks;
    uint64_t fast_resumes;
    uint64_t fr_fail[5];    /* SVCs and ERETs that went to their block without the dispatcher */
    uint64_t protect_kind[3]; /* a page becoming code, per CPU: not mapped writable, one entry, scan */
    uint64_t light_region[2]; /* user light fills: in the shared region (0x18..0x28 << 28), elsewhere */
    uint64_t chained_early;   /* exits chained as their block was placed */
    uint64_t wfe_waits;       /* WFEs that waited on the monitored word in place */
    uint64_t wfe_idle;        /* WFEs with nothing monitored that waited in place for an interrupt or event */
    uint64_t isr_waits;       /* ISR_EL1 reads that found nothing pending and waited as such a WFE would */
    uint64_t qos_moves;       /* this CPU's thread changing its class (HvQos) */
    uint64_t kind_insns[16], kind_words[16]; /* --stats: inline words by instruction kind (HvInsnKind), as translated */
    uint64_t posted_kind[4];
    uint64_t race_kind[3];    /* remote drops that raced: walk under way, cache fill under way, either during the drop */
    uint64_t race_other_page; /* HV_WALK_LOG: drops not counted as raced, the walks meanwhile being of other pages */  /* TLBIs other CPUs had to do themselves: a page or small range that raced, a big range, the rest (ASID, all) */
    uint64_t range_spared;    /* big user-range TLBIs that needed no cached targets dropped */
    uint64_t code_ijc[3];     /* code changes: no cached target into the page, its VA page's targets dropped, all dropped (HV_IJC_PAGES) */
    uint64_t ijc_reset_kind[4]; /* whole branch-cache drops: user half, kernel half, one process's by TLBI ASID, one process's by a range of 64 MB or more */
    uint64_t kernel_ranges;   /* big kernel-range TLBIs, dropped by range rather than with everything */
    uint64_t tlb_range_flushes; /* and that dropped only the TLB entries in the range */     /* of hv_ijc_resolve's lookups, ones that walked for the target page */   /* hv_ijc_resolve could not: chaining off/odd target, filters full, no TLB entry, block not made yet */   /* the same for hv_ijc_resolve's fills */
    uint64_t fill_kind[4];    /* ijc fills into an empty slot, over another live salt, over the same salt, over a dead salt */
    uint64_t flush_why[8];
    uint64_t flush_after_switch[4];
    uint64_t flush_checked, flush_check_entries, flush_check_bad, flush_check_af; /* HV_SWITCH_FLUSH=2: flushes checked, entries walked, out of date (the flush was done), only the access flag */
    uint64_t flush_skipped;   /* TLBI all here right after a process switch, left out (HV_SWITCH_FLUSH=1) */
    uint64_t flush_skipped_late; /* of them, 20-200 us after the switch at a PC seen within 20 us of one (HV_SWITCH_FLUSH=3) */ /* TLBI all here, by time since this CPU's last TTBR0 change: <2 us, <20 us, <200 us, later */
    struct { uint64_t pc, n; } flush_pc[8]; /* where TLBI all here comes from (first 8 PCs seen) */    /* whole-TLB flushes: TLBI all (local), TLBI all (shared), SCTLR, TTBR1, TCR, MAIR, range of everything, requests overflowed */
    uint64_t reset_why[8];    /* cache drops: full flush, TLBI by ASID, TLBI user VA, TLBI kernel VA, code change, user VA in every ASID (whole user half), keyed filter full, big user range */
    uint64_t why[6];          /* dispatcher entries by cause: chain fill, kick, exception/sysreg, interrupt, cached target, cache miss */
    uint64_t miss_kind[7];    /* cache misses by the branch that missed: RET, BR/BLR, B/BL, conditional, MSR, other, unknown */
    uint64_t translate_ticks, translated_insns, translated_words; /* time spent translating, guest and host code size */
    uint64_t retrans_va, retrans_vapa; /* translations of a VA (and VA+PA) translated before: diagnostics */
    uint64_t helper[12];      /* by HV_OP_* */
    HvNativeStats native;
    HvVImageStats vimage[1 + HV_VIMAGE_GROUPS]; /* all calls, then optional process groups */
    uint64_t vimage_unknown;
    uint64_t tlb_flushes, fetch_walks, exceptions, interrupts;
    uint64_t wfi, wfi_ticks;  /* WFI exits, host ticks spent asleep */
} HvStats;

#define HV_MAX_CPUS 8
_Static_assert(HV_MAX_CPUS <= UINT8_MAX, "block maker must hold every CPU index plus one");
#define HV_WHINT_MANY (1ull << 63) /* whint: more than three; else up to three TLB codes + 1, 16 bits each */

/* What each CPU has to itself and keeps across hv_cpu_reset (tests copy HvCpu
   structs around, so it lives here, by CPU index): its indirect-branch cache and
   the filters for dropping entries from it, the front cache of blocks, its
   interrupt lines and its wakeup. */
/* A process's user TLB entries, put aside when it is switched out (TTBR0 now
   names another address space) and put back when it comes back, as a TLB
   tagged by ASID keeps them. Any TLBI that could touch the address space
   (here or from another CPU) bumps gen; a stash whose gen moved is dropped. */
#define HV_STASHES 8
#define HV_STASH_CAP 1024
typedef struct HvTlbStash {
    uint64_t ttbr0;      /* the address space (0: empty); read by other CPUs */
    uint32_t gen;        /* bumped by TLBIs (atomic) */
    uint32_t saved_gen;  /* gen when the entries were saved */
    uint32_t n;
    uint64_t used;       /* for replacing the least recently saved */
    uint16_t *slot;      /* slot << 2 | table, as user_fills */
    HvTlbEntry *ent;
} HvTlbStash;

typedef struct HvPerCpu {
    /* Interrupt lines into this CPU, driven by the GIC. First and together:
       translated code reads both with one load (HvCpu.lines_ptr). */
    int irq_line, fiq_line;
    uint64_t *ijc;           /* indirect-branch cache tables (cpu->ijc points here) */
    uint64_t ijc_pages[2][1024]; /* hashed bitmap of the user pages any process cached targets in (for all-ASID TLBIs) */
    /* Hashed bitmap of (page, salt) pairs with cached targets: a TLBI for one
       address space drops its entries only if that address space cached
       something in the page. A new salt makes old bits meaningless, so this is
       only cleared (with the whole cache) when it gets an eighth full. */
    uint64_t ijc_keyed[1 << 14];
    uint32_t ijc_keyed_count;
    uint32_t ijc_tables_used; /* bit per flags value whose table was ever filled */
    /* Exactly which (user id, user page) pairs have cached targets: a hash set,
       so unmapping a big range of one address space drops only its code pages'
       entries instead of the whole address space's. Emptied with the user half. */
    uint64_t *ucode;
    uint32_t ucode_count;
    /* Per user id: which 32 MB chunks of its VA (hashed into 256) have cached
       targets, so a TLBI for a big range elsewhere (data, nearly always) drops nothing. */
    uint64_t (*cid_chunks)[4];
    uint64_t last_fill[2];
    /* Per half, hashed by (page ^ salt): which 256-byte pieces of the page have
       cached targets, so dropping a page clears 64 entries per piece instead of
       all 4096. A slot two keys wanted is spoiled (key ~0: scan it all); only
       this CPU empties one again, after clearing its page. */
    struct { uint64_t key, bits; } ijc_hint[2][4096];   /* page ^ salt of the last fill in each half: its filter bits are set already */
    uint64_t recent[16];      /* debugging: the last blocks the dispatcher entered (pc | el) */
    struct { uint64_t from, to, spsr; uint32_t kind, el; } elchg[16]; /* debugging: last exception entries (kind = type) and ERETs (kind 9) */
    uint32_t nelchg;
    uint64_t nrecent;
    /* Direct-mapped cache in front of the hash, with the VA beside the block so
       a slot holding another block is passed over without reading it. */
    struct { uint64_t va; struct HvBlock *b; } jc[1 << HV_JC_BITS];
    /* WFI sleeps on this; device threads, the GIC and other CPUs signal it. */
    pthread_mutex_t wake_mu;
    pthread_cond_t wake_cv;
    int wake_pending;
    int sleeping;                /* HV_SLEEP_*: only a CPU asleep needs a wake to reach the kernel */
    /* Work other CPUs ask of this one (only the owner may touch its TLB and
       branch cache while it runs). Posting bumps req_seq; the owner does the
       work at its next dispatcher entry and publishes ack_seq. */
    pthread_mutex_t req_mu;
    uint32_t req_flags;          /* HV_REQ_* */
    uint32_t nreq;
    struct { uint32_t op1, crn, crm, op2; uint64_t xt; } req[64]; /* TLBIs to apply */
    uint32_t nijc_page;
    uint64_t ijc_page[16];       /* code changed: cached targets to forget (hv_ijc_drop_code_page), queued as req */
    uint64_t req_seq, ack_seq;
    /* active: inside the dispatcher loop (0 while parked: WFI, powered off, at a
       flush barrier). tlb_live: active and not itself waiting for acks, i.e. it
       may be using TLB entries right now. */
    int active, tlb_live;
    uint32_t ack_waiters;        /* CPUs asleep in hv_cpu_sync waiting for ack_seq to move (HV_SYNC_WAIT) */
    uint32_t walk_seq;           /* odd while it walks page tables and fills its TLB (see hv_tlbi_drop_remote_va) */
    uint64_t walk_page[8];       /* the page walk k (walk_seq 2k -> 2k+1) fills, at [k % 8]; HV_WALK_ANY: a process switch */
    uint32_t ijc_seq;            /* odd while it checks a block's mapping in its TLB and caches it (hv_ijc_fill_checked) */
    uint64_t ijc_va[8];          /* the block VA ijc fill k (ijc_seq 2k -> 2k+1) checks, at [k % 8] */
    uint32_t thread;             /* its host thread (mach_port_t), for --stats: is a CPU waited for running at all */
    uint8_t phase;               /* for --stats, what a CPU others wait on is doing: HV_PHASE_* */
    HvTlbStash stash[HV_STASHES];
    uint64_t stash_clock;
    /* --stats counters this CPU bumps from its own thread (hv_cpu_stats), apart from the other CPUs': one shared copy
       had every CPU take the same cache lines from the others, millions of times a second on an idle iPad desktop.
       print_stats adds them up (hv_stats_total). reg_hist likewise: MRS/MSR/SYS by encoding (reads low, writes high
       32 bits), made on first use. */
    HvStats stats __attribute__((aligned(128)));
    uint64_t *reg_hist;
    /* --stats: where in the guest those MRS/MSR/SYS come from (a few hundred sites, made on first use). This CPU
       clears it when print_stats has read it (reg_site_gen), so a site that goes quiet leaves. */
    struct HvRegSite *reg_sites;
    uint32_t reg_site_gen;
    uint32_t isr_pending;        /* consecutive pending ISR_EL1 reads, capped at the reporting threshold */
    uint64_t isr_interrupts;     /* stats.interrupts at the last such read */
    uint64_t isr_last_spin;      /* counter when the last run reached the threshold */
    int qos_have;                /* HV_QOS_FAST or HV_QOS_SLOW: the class this CPU's thread last asked for */
    /* --stats: which guest process this CPU was running at its ticks (hv_proc_sample), started afresh like reg_sites. */
    struct HvProcSample *procs;  /* written by the sampling thread (hv_proc_sample_all), read by print_stats */
    uint32_t proc_gen;
    struct HvSpikeSample *spike;       /* this CPU's own thread writes it (hv_spike_sample), print_stats reads */
    uint32_t spike_gen, spike_n, spike_lost;
    int in_wait;                 /* waiting in place for an event (WFE, an empty ISR_EL1 read): the guest is idle */
    HvVImageHistory vimage;
} HvPerCpu;

/* One guest process a CPU was found running: its proc (xnu), its name, samples, of them in the kernel, of them in a
   thread of utility QoS or lower. */
typedef struct HvProcSample {
    uint64_t proc;
    char name[24];
    uint32_t n, el1, low;
} HvProcSample;
#define HV_PROC_SLOTS 32
/* --stats, only while the guest takes HV_SPIKE_IRQS interrupts a second or more: which loop is behind it. One in
   HV_SPIKE_EVERY system calls, and of the interrupts CPUs send each other, with the process and its callers. */
#define HV_SPIKE_IRQS 40000
#define HV_SPIKE_EVERY 64
#define HV_SPIKE_SLOTS 64
#define HV_SPIKE_FRAMES 7
typedef struct HvSpikeSample {
    uint64_t at[HV_SPIKE_FRAMES]; /* where it was made, and the return addresses above (PAC bits off) */
    char name[24];
    int32_t call;                 /* x16: a BSD call, negative a Mach trap; HV_SPIKE_SEND: an interrupt to other CPUs */
    uint32_t n;
} HvSpikeSample;
#define HV_SPIKE_SEND INT32_MIN
void hv_spike_sample(HvCpu *cpu, int32_t call, uint64_t pc);
/* --stats: the kicker, about once a millisecond: which guest process each running CPU has (not one asleep in WFI). */
void hv_proc_sample_all(struct HvMachine *m);
/* Best-effort XNU attribution. On failure return 0 and leave name alone. */
uint64_t hv_guest_process(HvCpu *cpu, char name[24]);
/* The QoS class xnu gives a guest thread (1 maintenance .. 6 user interactive), from its effective policy and base
   priority as thread_get_ipc_propagate_attr reads them. */
int hv_guest_qos(uint32_t effective_policy, int base_pri);

/* Efficiency cores (hv_qos_check). An iPad runs a thread of the guest's CPUs on a performance core at full clock: the
   iPad logs of builds 150-156 show the process drawing 5-6 W whether the Mac used one core or six, about 4 J per
   CPU-second at one core against 0.4 on the efficiency cores at the login window. So with no input for a while and
   the CPUs lightly loaded, their threads ask for a class the host keeps on its efficiency cores; input, or more load
   than those cores carry, brings them back. */
enum { HV_QOS_FAST, HV_QOS_SLOW, HV_QOS_POINTER };
typedef struct HvQos {
    int on;                      /* 0: the CPUs keep the fast class */
    int slow;                    /* qos_class_t when slow (fast: hv_qos_base) */
    uint64_t hold, period, settle; /* ticks: input keeps them fast this long; evaluation period; how long below down */
    double up, down;             /* busy CPU threads (smoothed) above which they go fast without input, below which back */
    uint64_t input_until;        /* latest expiration across overlapping input */
    uint64_t grace, grace_until; /* fast for the start, whatever the load */
    uint64_t grace_restored;     /* the start after a restore from a file (HV_EFFICIENCY_RESTORE_GRACE_S): ticks */
    int restored;                /* hv_qos_restored: this machine started from a saved file */
    uint64_t eval_at, last_eval, low_since;
    uint64_t cpu_ns[8];          /* each CPU thread's CPU time at the last evaluation */
    double busy;                 /* busy CPU threads, smoothed over about half a second */
    int want;                    /* HV_QOS_FAST or HV_QOS_SLOW: the state hv_qos_decide keeps */
    int apply;                   /* what the CPU threads take: want, or HV_QOS_POINTER while slow and the pointer moves */
    int why;                     /* while fast: 0 input, 1 load, 2 the start (grace) */
    uint64_t ticks[5];           /* --stats: time fast for input, fast for load, slow, in the pointer class, fast for the start */
    uint64_t switches;
    /* Only foreground guest work counts as load: the kicker samples the QoS of the guest thread each running CPU
       has (hv_proc_sample_all), and busy is scaled by the smoothed share of samples at fg_qos or above. */
    int fg_qos;                  /* HV_EFFICIENCY_FG_QOS: the lowest guest QoS that is foreground (0: all of it) */
    uint64_t qos_n[8];           /* samples by guest QoS: 0 not read, 1 maintenance .. 6 user interactive */
    uint64_t qos_seen[8];        /* at the last evaluation */
    double fg_w, all_w;          /* foreground and all samples per evaluation, smoothed like busy */
    double busy_fg;              /* busy times the foreground share: what the decision uses */
    /* One foreground guest thread running nearly all the time (a video decoder, a script, a compile step) is work
       someone waits for, however few CPUs are busy: it brings the CPUs back from the efficiency cores, and keeps
       them fast while it stays above thread_keep. The kicker measures each guest thread's share of a second. */
    double thread_up, thread_keep; /* HV_EFFICIENCY_THREAD_UP (0.9) / _KEEP (0.35): of one CPU */
    int held;                    /* fast for such a thread */
    uint32_t top_pm;             /* the busiest foreground guest thread in the last second, per mille (kicker) */
    uint64_t sampled_at, win_start; /* kicker: the last sampling round, the start of this second */
    struct { uint64_t thread, ticks; } thr[64]; /* kicker: foreground time per guest thread this second */
    /* Pointer moves alone (HV_EFFICIENCY_POINTER=default|utility|off; default on iOS, off on the Mac tool, where
       they are input like any other): from slow they take this middle class instead of the fast one, for the hold;
       clicks, keys, scrolling, touches and real load still make the CPUs fast. */
    int pointer_class;           /* qos_class_t, 0 when off */
    uint64_t pointer_at;         /* the last pointer move (hv_qos_pointer) */
} HvQos;
/* The state machine on its own (tests): what to want now, given busy CPU threads, the busiest foreground guest
   thread's share of a CPU and whether input is recent. */
int hv_qos_decide(HvQos *q, uint64_t now, double busy, double top, int input);
/* The class to apply (HV_QOS_*): hv_qos_decide, with a recent pointer move (pointer) taking the pointer class where
   that says slow, and counting as input once busy reaches down. */
int hv_qos_apply(HvQos *q, uint64_t now, double busy, double top, int input, int pointer);

/* One guest instruction's MRS/MSR/SYS count: reg is the encoding, with bit 16 set for a write. */
typedef struct HvRegSite {
    uint64_t pc;
    uint32_t reg;
    uint32_t n;
} HvRegSite;
#define HV_REG_SITES 256

/* How a CPU sleeps (HvPerCpu.sleeping), so a wake knows how to end it: on wake_cv (CPU_OFF, or WFI on a host
   without os_sync_wait_on_address), or in WFI on the wake_pending word itself (hv_wfi_on_address). */
enum { HV_SLEEP_NONE, HV_SLEEP_CONDVAR, HV_SLEEP_ADDRESS };
/* WFI sleeps with os_sync_wait_on_address on wake_pending (macOS 14.4, iOS 17.4; HV_WFI_CONDVAR=1: never): one system
   call to sleep and one to wake, with no mutex for the two sides to hand back and forth. */
int hv_wfi_on_address(void);
void hv_wfi_sleep_on_address(HvPerCpu *p, uint64_t ticks);

enum { HV_PHASE_RUN, HV_PHASE_TRANSLATE, HV_PHASE_HELPER, HV_PHASE_SYNC, HV_PHASE_FLUSH };
#define HV_REQ_TLB_ALL 1u   /* drop the whole TLB and branch cache */
#define HV_REQ_IJC_RESET 2u /* drop the branch cache (code changed) */

typedef struct HvMachine {
    int locks_initialized;
    HvRam ram[HV_MAX_RAM];
    int nram;
    HvRam *main_ram;     /* the largest region: guest RAM */
    HvMmio mmio[HV_MAX_MMIO];
    int nmmio;

    HvJitRegion jit;
    HvBlock *hash[HV_BLOCK_HASH];
    HvBlock *blocks;
    int nblocks;
    uint32_t max_blocks, max_slots; /* sized from the JIT region (machine.c) */
    int flush_pending;   /* set by helpers; the dispatcher flushes once the block has left. HV_FLUSH_EVICT: only room is needed */

    void *gic;
    /* Devices: called between blocks every so often and while the CPU waits.
       Returns the host time (mach_absolute_time units) of the next timer event, or 0. */
    uint64_t (*tick)(struct HvMachine *m, HvCpu *cpu);
    /* Timer-only tick (no device lock or device polling): called immediately on timer MSR writes. */
    uint64_t (*timer_tick)(struct HvMachine *m, HvCpu *cpu);
    void *tick_opaque;
    /* AppleVirtIOFS's FUSE replies have no creation-time field. */
    struct HvVfsTable *shared_files;
    int (*shared_birthtime)(struct HvVfsTable *, uint64_t node, uint64_t ino, uint64_t stamp[2]);
    /* GIC CPU interface system registers (ICC_*_EL1), reg = op0:op1:CRn:CRm:op2. */
    uint64_t (*icc_read)(struct HvMachine *m, HvCpu *cpu, uint32_t reg);
    void (*icc_write)(struct HvMachine *m, HvCpu *cpu, uint32_t reg, uint64_t v);

    /* Account compatibility (host/legacy_vmm.c): the one instruction in XNU's
       vmm-present sysctl handler whose answer account/activation/cloud processes
       receive. Set before CPUs start and never changed while they run. */
    int (*compat_match)(HvCpu *cpu, uint64_t pc);
    void (*compat_apply)(HvCpu *cpu);
    uint64_t compat_pc;          /* verified handler site, 0 until seen */
    uint32_t compat_proc_comm;   /* kernel profile's proc command offset */

    uint64_t stop_pc;    /* tests: leave the dispatcher when pc reaches this */
    void (*stop_hook)(HvCpu *cpu); /* debugging: call this there instead of leaving */
    uint64_t stop_pc2;   /* debugging: a second such place */
    uint32_t jit_gen;    /* full flushes so far, as blocks see them (HV_JIT_POISON checks) */
    int gen_checks;
    int trace;           /* print every block entered */
    int log;             /* 1: unknown sysregs, undefined instructions, unmapped accesses; 2: also every exception */
    int slow_mem;        /* tests: send every load and store through hv_mem_emulate */
    uint64_t switch_flush_pc[4]; /* HV_SWITCH_FLUSH=3: PCs of the TLBI VMALLE1s seen within 20 us of a TTBR0 change (xnu's pmap switch) */
    uint64_t access_pc;  /* guest PC of the load/store being emulated, for logs */
    uint64_t watch_va;   /* debugging: log every write that touches this guest VA (0: off) */
    uint64_t watch_pa;   /* debugging: the same by physical address */
    HvStats stats, last_stats;
    uint64_t stats_start, stats_last; /* primary CPU's sampling times for this VM */
    uint32_t reg_site_gen;    /* bumped by print_stats once it has read every CPU's reg_sites */
    uint32_t proc_gen;        /* the same for the CPUs' procs */
    uint32_t spike_gen;       /* and for their spike samples */
    uint32_t spike;           /* interrupts a second over the last second or so, if HV_SPIKE_IRQS or more (the kicker) */
    uint64_t spike_irqs, spike_at;
    uint64_t stats_last_busy; /* CPU time in nanoseconds at the previous sample */
    int chain;               /* block chaining and the indirect-branch cache are enabled */
    uint64_t *slots;         /* chainable exits' targets (0: not chained) */
    uint32_t *slot_site;     /* JIT word offset + 1 (0: NULL) of the B chaining rewrites */
    uint32_t *slot_stub;     /* JIT word offset + 1 (0: NULL) of that B's stub while unchained */
    uint32_t *slot_cond;     /* JIT word offset + 1 (0: NULL) of conditional branch retargeted by chaining */
    /* Exits to another page (see put_branch_exit): the host addend the target
       page's TLB entry must hold for the exit to go straight to the chained
       block (0: a same-page exit), and once chained, the target's physical page
       (| 1) so that invalidating its code can unchain it. Doubly linked on HvRam.xhead
       through slot_xnext/slot_xprev (slot + 1, 0 at the ends) for O(1) removal on eviction. */
    uint64_t *slot_xa, *slot_xpa;
    uint32_t *slot_xnext, *slot_xprev, nxchained;
    /* Incoming slots for each target segment, indexed by slot number. slot_tseg also records
       whether chaining patched an instruction. seg_slots lists exits owned by each source segment. */
    uint8_t *slot_tseg;
    uint64_t *incoming_bits;
    uint32_t incoming_stride, incoming_used[HV_JIT_MAX_SEGS]; /* bitmap words per segment and used prefix */
    uint32_t *seg_slots[HV_JIT_MAX_SEGS];
    uint32_t seg_slots_len[HV_JIT_MAX_SEGS], seg_slots_cap[HV_JIT_MAX_SEGS];
    uint32_t slot_trash_head; /* lock-free singly linked list through slot_xnext for aborted/discarded translations */
    uint32_t nslots;         /* slots ever handed out since the last full flush (may run past max_slots) */
    /* Slots freed when a code-cache segment was taken back (their exits went with it), handed out again before new
       ones: slot_free[slot_take++] while slot_take < nslot_free. Only changed with every CPU stopped. */
    uint32_t *slot_free, nslot_free, slot_take;
    /* Fixed-size chunks inside m->blocks assigned per JIT segment so eviction only drops one segment's chunks. */
    uint32_t block_chunk, nblock_chunks, free_chunk_head;
    uint16_t *chunk_len, *chunk_seg;
    uint32_t *chunk_next;
    uint32_t seg_chunk_head[HV_JIT_MAX_SEGS], seg_chunk_tail[HV_JIT_MAX_SEGS];
    HvCpu *cpu;              /* CPU 0: the one that polls devices */
    HvCpu *cpus[HV_MAX_CPUS]; /* every CPU, so device and invalidation code can ask them to leave */
    int ncpus;
    HvPerCpu percpu[HV_MAX_CPUS];
    /* With more than one CPU, only the holder of this runs guest code (a fair
       ticket lock, handed over at every kick and while a CPU sleeps). */
    int big_lock_on;
    /* Devices, the GIC and the ICC registers: one CPU at a time (recursive). */
    pthread_mutex_t dev_mu;
    /* Translating and inserting blocks, the JIT region and the slots. */
    pthread_mutex_t tr_mu;
    /* Stopping every CPU to flush all translations. */
    pthread_mutex_t stw_mu;
    pthread_cond_t stw_cv;
    int stw_active;
    /* A thread of its own reads the next eviction's pages back while the segment before it fills (dispatch.c,
       evict_ahead): ahead_end is the ring end it last did so for. Started the first time it is needed. */
    pthread_mutex_t ahead_mu;
    pthread_cond_t ahead_cv;
    pthread_t ahead_thread;
    int ahead_started, ahead_req, ahead_stop;
    size_t ahead_end;
    pthread_mutex_t big_mu;
    pthread_cond_t big_cv;
    uint64_t big_next, big_serving;
    void (*cpu_became_active)(void); /* host timer thread may be parked with every guest CPU idle */
    int stats_interval;  /* seconds between --stats lines, 0 = off */
    /* --profile: host PCs of the CPU thread sampled every millisecond, drained by the stats line. */
    uint64_t *prof;
    uint32_t prof_head, prof_tail;
    /* The host counter when the machine started: every CPU's CNTVOFF, so the guest's virtual counter (its
       mach_absolute_time) starts near 0 as on a Mac or under Virtualization.framework. With the host's own
       count (days of uptime) macOS 12 took the user as idle for that long and put itself to sleep while
       still starting up: its window server never drew. */
    uint64_t cntvoff;
    uint64_t counter_jump; /* ticks the guest's counter still has to move on by (hv_machine_jump_counter) */
    char vimage_procs[HV_VIMAGE_GROUPS][24]; /* optional guest process prefixes */
    uint64_t vimage_epoch;
    HvQos qos;           /* efficiency cores: see HvQos */
    int kernel_named; /* the guest kernel's version string has been looked for (print_stats) */
    uint8_t idle_poll_ms; /* fallback for WFI with no imminent timer. Zero keeps the 10 ms default. */
} HvMachine;

/* Where a CPU's own thread counts for --stats: its HvPerCpu copy (CPUs made without one, in some tests: the machine's). */
static inline HvStats *hv_cpu_stats(HvCpu *cpu) {
    return cpu->pc_state ? &cpu->pc_state->stats : &cpu->m->stats;
}

/* The machine's counters plus every CPU's own (the keyed tables small_at and flush_pc are the machine's alone). */
void hv_stats_total(const HvMachine *m, HvStats *out);
/* Blocks entered so far, every CPU's. */
uint64_t hv_stats_blocks(const HvMachine *m);

static inline uint32_t hv_block_hash(uint64_t va, uint64_t pa, uint32_t flags) {
    uint64_t h = (va >> 2) ^ (pa >> 2) * 0x9e3779b97f4a7c15ull ^ flags;
    return (uint32_t)(h ^ (h >> 29)) & (HV_BLOCK_HASH - 1);
}

/* Lock-free: blocks are only added (release store) until a flush or an eviction, which stop every CPU. */
static inline HvBlock *hv_block_find(HvMachine *m, uint32_t h, uint64_t va, uint64_t pa, uint32_t flags, uint32_t gen) {
    for (HvBlock *b = __atomic_load_n(&m->hash[h], __ATOMIC_ACQUIRE); b; b = __atomic_load_n(&b->next, __ATOMIC_ACQUIRE))
        if (b->va == va && b->pa == pa && b->flags == flags && b->gen == gen) return b;
    return NULL;
}

int hv_machine_init(HvMachine *m, size_t jit_bytes);
/* The same with JIT memory the host provides (iOS: the region a debugger granted and its writable alias). */
int hv_machine_init_jit(HvMachine *m, void *rx, void *rw, size_t jit_bytes);
void hv_machine_free(HvMachine *m);
int hv_machine_add_ram(HvMachine *m, uint64_t pa, uint64_t size, void *host, int readonly);
int hv_machine_add_mmio(HvMachine *m, uint64_t pa, uint64_t size, void *opaque,
                        uint64_t (*read)(void *, uint64_t, unsigned),
                        void (*write)(void *, uint64_t, uint64_t, unsigned), const char *name);

HvRam *hv_ram_lookup(HvMachine *m, uint64_t pa);
/* Diagnostics: the block whose code starts at or before host address pc (nearest), or NULL. */
HvBlock *hv_block_at(HvMachine *m, const uint32_t *pc);
void hv_reset_block_chunks(HvMachine *m);

static inline uint32_t hv_jit_seg_of(const HvMachine *m, const uint32_t *p) {
    if (!m->jit.seg_words || !p || p < m->jit.base) return 0u;
    size_t seg = (size_t)(p - m->jit.base) / m->jit.seg_words;
    return seg < HV_JIT_MAX_SEGS ? (uint32_t)seg : 0u;
}

static inline uint32_t hv_slot_enc(const HvMachine *m, const uint32_t *p) {
    return p ? (uint32_t)(p - m->jit.base) + 1u : 0u;
}

static inline uint32_t *hv_slot_dec(const HvMachine *m, uint32_t enc) {
    return enc ? m->jit.base + (enc - 1u) : NULL;
}

enum { HV_SLOT_PATCHED = 0x80 };
_Static_assert(HV_JIT_MAX_SEGS < HV_SLOT_PATCHED, "target segment must fit with the patch flag");

static inline uint64_t *hv_incoming_bits(HvMachine *m, uint32_t seg) {
    return m->incoming_bits + (size_t)seg * m->incoming_stride;
}

static inline void hv_slot_target_insert(HvMachine *m, uint32_t seg, uint32_t idx, int patched) {
    uint32_t word = idx >> 6;
    hv_incoming_bits(m, seg)[word] |= UINT64_C(1) << (idx & 63);
    if (word >= m->incoming_used[seg]) m->incoming_used[seg] = word + 1;
    m->slot_tseg[idx] = (uint8_t)((seg + 1u) | (patched ? HV_SLOT_PATCHED : 0));
}

static inline void hv_slot_target_remove(HvMachine *m, uint32_t idx) {
    uint8_t tag = m->slot_tseg[idx] & ~HV_SLOT_PATCHED;
    if (!tag) return;
    hv_incoming_bits(m, tag - 1u)[idx >> 6] &= ~(UINT64_C(1) << (idx & 63));
    m->slot_tseg[idx] = 0;
}

static inline void hv_slot_xlist_insert(HvMachine *m, HvRam *ram, uint64_t pg, uint32_t idx) {
    uint32_t old_head = ram->xhead[pg];
    m->slot_xnext[idx] = old_head;
    m->slot_xprev[idx] = 0;
    if (old_head) m->slot_xprev[old_head - 1] = idx + 1u;
    ram->xhead[pg] = idx + 1u;
    m->nxchained++;
}

static inline void hv_slot_xlist_unlink(HvMachine *m, uint32_t idx) {
    uint64_t xpa = m->slot_xpa[idx];
    if (!xpa) return;
    HvRam *ram = hv_ram_lookup(m, xpa & ~1ull);
    if (ram) {
        uint64_t pg = (xpa - ram->pa) >> HV_TLB_PAGE_BITS;
        uint32_t prev = m->slot_xprev[idx], next = m->slot_xnext[idx];
        if (prev) m->slot_xnext[prev - 1] = next;
        else if (pg < ram->npages && ram->xhead[pg] == idx + 1u) ram->xhead[pg] = next;
        if (next) m->slot_xprev[next - 1] = prev;
        m->nxchained--;
    }
    m->slot_xpa[idx] = 0;
    m->slot_xnext[idx] = 0;
    m->slot_xprev[idx] = 0;
}

static inline void hv_slot_trash_push(HvMachine *m, uint32_t idx) {
    uint32_t h = __atomic_load_n(&m->slot_trash_head, __ATOMIC_RELAXED);
    do {
        m->slot_xnext[idx] = h;
    } while (!__atomic_compare_exchange_n(&m->slot_trash_head, &h, idx + 1u, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

/* Drop the translations made from the RAM page holding pa (it was written, or the guest invalidated it). */
void hv_invalidate_code(HvMachine *m, uint64_t pa);
void hv_ret_clear(HvCpu *cpu);
int hv_ic_ivau_drops(void);
/* Settings that say how to translate or wait, to compare ways of doing it in one running guest
   ("knob NAME VALUE" in HV_INPUT_FILE; a new way starts from an empty code cache). Each starts
   from the environment variable named in hv_knob_names. */
enum { HV_K_NO_RAS, HV_K_SUPERBLOCKS, HV_K_GROUPS, HV_K_WFI_SPIN, HV_K_FLUSH, HV_K_TEST1, HV_K_TEST2, HV_K_TEST3, HV_K_TLBT, HV_K_JITCAP, HV_K_RECHECK, HV_K_SYNCWAIT, HV_K_SWITCHFLUSH, HV_K_RANGEDROP, HV_K_MOVIMM, HV_K_PREDSTAT, HV_K_WALKLOG, HV_K_HOIST, HV_K_IJCPAGES, HV_K_DNSPROXY, HV_K_JITSEGS, HV_K_FLUSHALL, HV_K_STREAM_LOOPS, HV_K_NATIVE_CALLS, HV_K_PROFILE_VIMAGE, HV_K_JIT_GATHER, HV_K_JIT_REFILL, HV_K_INDEXED_STREAMS, HV_K_LOAD_FORWARD, HV_K_DISPLAY_TIMER, HV_K_LAST_REFRESH, HV_K_COUNT };
extern int hv_knob[HV_K_COUNT];
/* A direct branch to another page calls hv_xjump_call_thunk for the cache lookup and does the final branch itself,
   so the CPU predicts each site's target on its own instead of all of them at the thunk's one BR. HV_XJUMP_CALL=0:
   through hv_xjump_thunk as before. Read once at start (each CPU's xjump_thunk and the emitted sites must agree), so
   not a knob. */
extern int hv_xjump_call;
int hv_knob_set(HvMachine *m, const char *name, int value);
/* Debugging (HV_WATCH): which pages keep losing their translations. */
extern uint32_t *hv_smc_counts;
extern uint64_t *hv_smc_last;
extern uint64_t hv_smc_pages, hv_smc_cpu, hv_smc_dma;
/* A device wrote guest memory directly: translations made from it are out of date. Any thread. */
void hv_dma_written(HvMachine *m, uint64_t pa, uint64_t len);
HvMmio *hv_mmio_lookup(HvMachine *m, uint64_t pa);
/* Host pointer for `len` bytes of guest RAM at pa, or NULL. */
void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t len);

/* Physical accesses from C (page-table walks, devices doing DMA, slow paths). */
int hv_phys_read(HvMachine *m, uint64_t pa, void *buf, unsigned len);
int hv_phys_write(HvMachine *m, uint64_t pa, const void *buf, unsigned len);

void hv_cpu_reset(HvCpu *cpu, HvMachine *m); /* CPU 0 */
void hv_cpu_reset_index(HvCpu *cpu, HvMachine *m, uint32_t index);
/* The CPU this thread runs (NULL outside the dispatcher: tests, devices). */
extern __thread HvCpu *hv_self;
void hv_dev_lock(HvMachine *m);
void hv_dev_unlock(HvMachine *m);
/* Ask another CPU to apply a TLBI (or HV_REQ_* work); returns the sequence to wait for. */
uint64_t hv_cpu_post_tlbi(HvCpu *target, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint64_t xt);
uint64_t hv_cpu_post(HvCpu *target, uint32_t flags);
uint64_t hv_cpu_post_ijc_page(HvCpu *target, uint64_t v);
/* On cpu's own thread: code changed in a page cached as branch targets at VA page v (| 2), or v = 1 (none):
   forget the return predictions and those targets (mmu.c). */
void hv_ijc_drop_code_page(HvCpu *cpu, uint64_t v);
/* Wait until target has done everything up to seq (or is parked, and will before it runs). */
void hv_cpu_sync(HvCpu *self, HvCpu *target, uint64_t seq);
/* The owner: do what other CPUs asked. */
void hv_cpu_process_requests(HvCpu *cpu);
void hv_cpu_ack_wake(HvCpu *cpu);
void hv_big_lock(HvMachine *m);
void hv_big_unlock(HvMachine *m);
/* Let a waiting CPU run (the lock is held again on return). */
void hv_big_yield(HvMachine *m);
/* Make every CPU leave its block at the next exit. */
void hv_machine_kick_all(HvMachine *m);
/* Publish a terminal reason, then wake all CPUs, including CPU_OFF waits.
   A later host stop must not overwrite the guest's shutdown/panic reason. */
void hv_machine_halt(HvMachine *m, enum HvHaltReason reason);
/* Wake one CPU out of WFI (and make it leave its block). */
void hv_cpu_wake(HvCpu *cpu);
/* Efficiency cores (HvQos): the class the host gave the CPU threads (hv_vm_cpu_qos sets it before they start), user
   input (any thread), and each CPU thread's own look at whether to change class (it may only change its own). */
extern int hv_qos_base;
uint64_t mach_absolute_time(void);
void hv_qos_boost(HvQos *q, uint64_t now);
static inline void hv_qos_input(HvMachine *m) {
    if (m->qos.on) hv_qos_boost(&m->qos, mach_absolute_time());
}
void hv_qos_pointer(HvMachine *m); /* a pointer move: hv_qos_input unless HV_EFFICIENCY_POINTER */
void hv_qos_restored(HvMachine *m); /* before the CPUs start: the machine was restored from a file (its own start) */
void hv_qos_follow(HvCpu *cpu, uint64_t now);
static inline void hv_qos_check(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    if (!m->qos.on || !cpu->pc_state) return;
    uint64_t now = mach_absolute_time();
    if (now >= __atomic_load_n(&m->qos.eval_at, __ATOMIC_RELAXED) ||
        __atomic_load_n(&m->qos.apply, __ATOMIC_RELAXED) != cpu->pc_state->qos_have)
        hv_qos_follow(cpu, now);
}
/* CPU thread: an ISR_EL1 read found nothing pending; wait as a WFE with nothing monitored would (dispatch.c). */
void hv_isr_poll_wait(HvCpu *cpu);
/* Make it leave its block at the next checked exit, without waking it from WFI. */
void hv_cpu_kick(HvCpu *cpu);

/* From any thread: device work is waiting for the CPU thread's tick. Makes a
   running block leave and ends a WFI sleep. */
void hv_machine_wake(HvMachine *m);

/* From any thread, with the CPUs running: move the guest's counter on by ticks, once they have all stopped for it. */
void hv_machine_jump_counter(HvMachine *m, uint64_t ticks);

#endif
