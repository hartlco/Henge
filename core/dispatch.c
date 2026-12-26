#include "dispatch.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "exception.h"
#include "hostmem.h"
#include "../host/disk.h"
#include <dispatch/dispatch.h>
#include "memop.h"
#include "mmu.h"
#include "native_calls.h"
#include "sysreg.h"
#include "translate.h"

static int poison_on(void) {
    static int poison = -1;
    if (poison < 0) poison = getenv("HV_JIT_POISON") != NULL;
    return poison;
}

/* Was this code translated before? (hashed, approximate). Cleared on a full flush or eviction so the diagnostic
   counts retranslations in the current cache window rather than saturating. */
static uint64_t seen_va[1 << 18], seen_vapa[1 << 18];
static void reset_retrans(void) { memset(seen_va, 0, sizeof seen_va); memset(seen_vapa, 0, sizeof seen_vapa); }

void hv_flush_blocks(HvMachine *m) {
    /* Every other CPU is parked (stop_the_world): the one moment the TLB layout can change. */
    if ((hv_knob[HV_K_TLBT] != 0) != hv_tlb_tmajor) {
        hv_tlb_tmajor = hv_knob[HV_K_TLBT] != 0;
        for (int i = 0; i < m->ncpus; i++)
            if (m->cpus[i]) {
                m->cpus[i]->nkernel_fills = HV_KERNEL_FILLS + 1; /* the logs hold slots of the old layout: clear it all */
                hv_tlb_flush(m->cpus[i]);
            }
    }
    m->stats.block_flushes++;
    __atomic_add_fetch(&m->jit_gen, 1, __ATOMIC_SEQ_CST);
    reset_retrans();
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) {
            hv_ijc_reset(m->cpus[i], 0);
            hv_ijc_reset(m->cpus[i], 1);
            hv_ret_clear(m->cpus[i]); /* they point at code that is going */
            memset(m->percpu[i].jc, 0, sizeof m->percpu[i].jc);
        }
    memset(m->hash, 0, sizeof m->hash);
    m->nblocks = 0;
    hv_reset_block_chunks(m);
    m->nslots = 0;
    m->nslot_free = m->slot_take = 0;
    m->nxchained = 0;
    m->slot_trash_head = 0;
    for (int i = 0; i < HV_JIT_MAX_SEGS; i++) {
        if (m->incoming_used[i])
            memset(hv_incoming_bits(m, i), 0, (size_t)m->incoming_used[i] * sizeof *m->incoming_bits);
        m->incoming_used[i] = 0;
        m->seg_slots_len[i] = 0;
    }
    for (int i = 0; i < m->nram; i++) memset(m->ram[i].xhead, 0, m->ram[i].npages * sizeof *m->ram[i].xhead); /* slots restart from 0 */
    hv_jit_reset(&m->jit);
    __atomic_store_n(&m->ahead_end, 0, __ATOMIC_RELAXED); /* the ring starts over: read ahead for its end again */
    m->jit.limit = hv_knob[HV_K_JITCAP] > 0 ? ((size_t)hv_knob[HV_K_JITCAP] << 20) / sizeof(uint32_t) : 0; /* MB of it to use (testing) */
    hv_jit_ring(&m->jit, hv_knob[HV_K_JITSEGS] ? (uint32_t)hv_knob[HV_K_JITSEGS] : 8); /* after the limit: segments of what is used */
    /* HV_JIT_POISON: nothing old is left to run, so a stale pointer faults where it is used. */
    m->gen_checks = poison_on();
    if (m->gen_checks) hv_jit_poison(&m->jit, m->jit.base, m->jit.capacity);
}

/* The code cache as a ring: when it fills, only the oldest segment's blocks go, not every block. A full flush made
   the guest translate its whole working set again at once (a macOS 27 boot on a phone filled 1.5 GB in about three
   minutes, and every flush after that started the storm over); the blocks kept are mostly the hot ones, and the ones
   that went come back one by one as they are run.

   What can lead into the segment, and how it stops: the hash and the per-CPU front caches (rebuilt and emptied),
   the indirect-branch caches and return predictions (emptied, as a flush does), exits chained into its blocks from
   blocks elsewhere (sent back to their stubs, as hv_invalidate_code does for a page), and a CPU's chunk of space there
   (seg_epoch). Exits whose own code was there free their slots for new blocks. */
/* The process's page faults so far (TASK_EVENTS_INFO: about a microsecond). */
static uint64_t task_faults(uint64_t *pageins) {
    task_events_info_data_t e;
    mach_msg_type_number_t n = TASK_EVENTS_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&e, &n) != KERN_SUCCESS) return 0;
    if (pageins) *pageins = (uint32_t)e.pageins;
    return (uint32_t)e.faults;
}

void hv_evict_blocks(HvMachine *m) {
    HvJitRegion *r = &m->jit;
    if (!r->seg_words || r->too_big) {
        m->stats.flush_full++;
        hv_flush_blocks(m);
        return;
    }
    uint64_t t0 = mach_absolute_time(), faults0 = task_faults(NULL);
    uint32_t seg = hv_jit_evict_next(r);
    m->stats.evictions++;
    reset_retrans();
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) {
            hv_ijc_reset(m->cpus[i], 0);
            hv_ijc_reset(m->cpus[i], 1);
            hv_ret_clear(m->cpus[i]);
            memset(m->percpu[i].jc, 0, sizeof m->percpu[i].jc);
        }
    /* Phase 0: drop only the blocks in the evicted segment and unlink them from the hash table. */
    uint32_t dropped = 0;
    uint32_t first_c = m->seg_chunk_head[seg], last_c = m->seg_chunk_tail[seg];
    for (uint32_t c = first_c; c != ~0u; c = m->chunk_next[c]) {
        uint32_t len = m->chunk_len[c];
        HvBlock *arr = &m->blocks[(size_t)c * m->block_chunk];
        for (uint32_t i = 0; i < len; i++) {
            HvBlock *b = &arr[i];
            if (b->hash_prev)
                m->blocks[b->hash_prev - 1].next = b->next;
            else
                m->hash[hv_block_hash(b->va, b->pa, b->flags)] = b->next;
            if (b->next) b->next->hash_prev = b->hash_prev;
        }
        dropped += len;
        m->chunk_len[c] = 0;
    }
    if (first_c != ~0u) {
        m->chunk_next[last_c] = m->free_chunk_head;
        m->free_chunk_head = first_c;
        m->seg_chunk_head[seg] = m->seg_chunk_tail[seg] = ~0u;
    }
    m->nblocks -= (int)dropped;
    m->stats.evict_blocks += dropped;
    uint64_t t1 = mach_absolute_time();
    m->stats.evict_phase[0] += t1 - t0;
    uint64_t faults1 = task_faults(NULL);
    if (faults1 >= faults0) m->stats.evict_phase_faults[0] += faults1 - faults0;
    /* The words rewritten below, for one instruction-cache pass at the end. */
    static uint32_t **words;
    static size_t nwords_cap;
    size_t nwords = 0;
    /* Phase 1: keep unconsumed free slots, drain discarded slots, free all slots owned by the evicted segment,
       and unchain surviving exits elsewhere that led into the evicted segment. */
    uint32_t nfree = 0;
    if (m->slot_take < m->nslot_free) {
        nfree = m->nslot_free - m->slot_take;
        memmove(m->slot_free, m->slot_free + m->slot_take, nfree * sizeof *m->slot_free);
    }
    for (uint32_t k = m->slot_trash_head; k;) {
        uint32_t idx = k - 1u;
        k = m->slot_xnext[idx];
        m->slot_xnext[idx] = 0;
        m->slot_free[nfree++] = idx;
    }
    m->slot_trash_head = 0;
    uint32_t *ss = m->seg_slots[seg];
    uint32_t nss = m->seg_slots_len[seg];
    for (uint32_t i = 0; i < nss; i++) {
        uint32_t idx = ss[i];
        /* The source block is gone. Its patch sites and addend are initialized
           again when the translator takes the slot. Only live links need undoing. */
        if (m->slot_tseg[idx]) {
            hv_slot_target_remove(m, idx);
            if (m->slot_xpa[idx]) hv_slot_xlist_unlink(m, idx);
            m->slots[idx] = 0;
        }
    }
    if (nss) {
        memcpy(m->slot_free + nfree, ss, nss * sizeof *ss);
        nfree += nss;
    }
    m->seg_slots_len[seg] = 0;
    uint32_t unchained = 0, slot_only = 0;
    uint64_t *incoming = hv_incoming_bits(m, seg);
    for (uint32_t w = 0; w < m->incoming_used[seg]; w++) {
        uint64_t bits = incoming[w];
        if (!bits) continue;
        incoming[w] = 0;
        while (bits) {
            uint32_t idx = w * 64 + (uint32_t)__builtin_ctzll(bits);
            bits &= bits - 1;
            int patched = m->slot_tseg[idx] & HV_SLOT_PATCHED;
            m->slot_tseg[idx] = 0;
            m->slots[idx] = 0;
            if (m->slot_xpa[idx]) hv_slot_xlist_unlink(m, idx);
            unchained++;
            if (!patched) {
                slot_only++;
                continue;
            }
            size_t before = nwords;
            uint32_t *site = hv_slot_dec(m, m->slot_site[idx]);
            uint32_t *stub = hv_slot_dec(m, m->slot_stub[idx]);
            if (site && stub) {
                uint32_t insn = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff);
                if (nwords + 2 > nwords_cap) {
                    size_t cap = nwords_cap ? nwords_cap * 2 : 65536;
                    uint32_t **w = realloc(words, cap * sizeof *w);
                    if (!w) abort();
                    words = w, nwords_cap = cap;
                }
                /* A branch that could not reach its target still points to the stub. */
                if (hv_jit_read(r, site) != insn) {
                    hv_jit_write(r, site, &insn, 4);
                    words[nwords++] = site;
                }
                uint32_t *cond = hv_slot_dec(m, m->slot_cond[idx]);
                if (cond) {
                    uint32_t old = hv_jit_read(r, cond), insn = old;
                    if (hv_branch_retarget(&insn, site - cond) && insn != old) {
                        hv_jit_write(r, cond, &insn, 4);
                        words[nwords++] = cond;
                    }
                }
            }
            slot_only += nwords == before;
        }
    }
    m->stats.evict_unchained += unchained;
    m->stats.evict_slot_only += slot_only;
    m->incoming_used[seg] = 0;
    m->nslot_free = nfree;
    m->slot_take = 0;
    uint64_t t2 = mach_absolute_time();
    m->stats.evict_phase[1] += t2 - t1;
    uint64_t faults2 = task_faults(NULL);
    if (faults2 >= faults1) m->stats.evict_phase_faults[1] += faults2 - faults1;
    hv_jit_finish_words(r, words, nwords);
    m->stats.evict_phase[2] += mach_absolute_time() - t2;
    if (poison_on()) { /* HV_JIT_POISON: anything still leading into the segment faults there */
        m->gen_checks = 1;
        hv_jit_poison(r, r->base + (size_t)seg * r->seg_words, r->seg_words);
    }
    uint64_t faults = task_faults(NULL);
    if (faults >= faults0) m->stats.evict_faults += faults - faults0;
    m->stats.evict_ticks += mach_absolute_time() - t0;
}

/* Before every CPU stops for an eviction: read back the pages it will touch, on the CPU that needs the room, while
   the others run on. Under memory pressure iPadOS compresses what Henge has not used for a while, and the
   bookkeeping of the oldest segment's exits is just that: editing photos on an iPad (build 178, 8 GB guest, 4-8 GB of
   the app compressed), evictions took 100-700 ms each with every guest CPU stopped, nearly all of it in the slot
   arrays (174K page faults over 189 evictions) -- the Mac froze for that long, every minute or two. Read first, the
   stopped part is the work alone.
   Only reads, of arrays that never move, with every index read checked: the other CPUs change them as it goes. The
   one list that can move (seg_slots, should a CPU with room left in the segment add a block there) is copied under the
   translation lock. The CPU is parked meanwhile, so nobody waits for its acknowledgements, and a flush can go ahead. */
static void park(HvCpu *cpu);
static void unpark(HvCpu *cpu);
#define WARM(p) (sink += *(const volatile uint8_t *)(p))
static uint64_t warm_sink; /* so the reads are not optimized away */

static void warm_xlist(HvMachine *m, uint32_t idx, uint64_t *sinkp) {
    uint64_t sink = 0, xpa = m->slot_xpa[idx];
    if (xpa) {
        uint32_t prev = m->slot_xprev[idx], next = m->slot_xnext[idx];
        if (prev && prev - 1u < m->max_slots) WARM(&m->slot_xnext[prev - 1u]);
        else {
            HvRam *ram = hv_ram_lookup(m, xpa & ~1ull);
            uint64_t pg = ram ? (xpa - ram->pa) >> HV_TLB_PAGE_BITS : 0;
            if (ram && pg < ram->npages) WARM(&ram->xhead[pg]);
        }
        if (next && next - 1u < m->max_slots) WARM(&m->slot_xprev[next - 1u]);
    }
    *sinkp += sink;
}

static int warm_on(void) { /* HV_EVICT_WARM=0: no reading back, ahead or at the eviction; stop at once, as before */
    static int on = -1;
    if (on < 0) on = !getenv("HV_EVICT_WARM") || atoi(getenv("HV_EVICT_WARM")) != 0;
    return on;
}

/* The exits owned by segment seg's blocks, copied under the translation lock (*n of them; NULL if none). */
static uint32_t *warm_own(HvMachine *m, uint32_t seg, uint32_t *n) {
    pthread_mutex_lock(&m->tr_mu);
    uint32_t nown = m->seg_slots_len[seg];
    uint32_t *own = nown ? malloc((size_t)nown * sizeof *own) : NULL;
    if (own) memcpy(own, m->seg_slots[seg], (size_t)nown * sizeof *own);
    pthread_mutex_unlock(&m->tr_mu);
    *n = own ? nown : 0;
    return own;
}

/* Read what taking back segment seg will touch (own: warm_own's copy, freed here). */
static void warm_read(HvMachine *m, uint32_t seg, uint32_t *own, uint32_t nown) {
    uint64_t sink = 0;
    uint32_t max = m->max_slots;
    /* Phase 0: the segment's blocks, and their neighbours on the hash chains. */
    uint32_t c = m->seg_chunk_head[seg];
    for (uint32_t n = 0; c < m->nblock_chunks && n < m->nblock_chunks; n++, c = m->chunk_next[c]) {
        uint32_t len = m->chunk_len[c];
        if (len > m->block_chunk) len = m->block_chunk;
        const HvBlock *arr = &m->blocks[(size_t)c * m->block_chunk];
        for (uint32_t i = 0; i < len; i++) {
            const HvBlock *b = &arr[i], *next = b->next;
            uint32_t prev = b->hash_prev;
            if (prev && prev - 1u < m->max_blocks) WARM(&m->blocks[prev - 1u]);
            else WARM(&m->hash[hv_block_hash(b->va, b->pa, b->flags)]);
            if (next >= m->blocks && next < m->blocks + m->max_blocks) WARM(next);
        }
    }
    /* Phase 1: the free and discarded slots... */
    uint32_t nfree = __atomic_load_n(&m->nslot_free, __ATOMIC_RELAXED);
    for (size_t i = 0, end = (size_t)nfree + nown < max ? (size_t)nfree + nown : max; i < end; i += 1024) WARM(&m->slot_free[i]);
    uint32_t k = __atomic_load_n(&m->slot_trash_head, __ATOMIC_RELAXED);
    for (uint32_t n = 0; k && k - 1u < max && n < max; n++) k = m->slot_xnext[k - 1u];
    /* ...the exits of the segment's own blocks... */
    for (uint32_t i = 0; i < nown; i++) {
        uint32_t idx = own[i];
        if (idx >= max) continue;
        uint8_t tag = m->slot_tseg[idx] & (uint8_t)~HV_SLOT_PATCHED;
        if (!tag) continue;
        if (tag - 1u < HV_JIT_MAX_SEGS) WARM(&hv_incoming_bits(m, tag - 1u)[idx >> 6]);
        WARM(&m->slots[idx]);
        warm_xlist(m, idx, &sink);
    }
    free(own);
    /* ...and the exits elsewhere chained into it. */
    const uint64_t *incoming = hv_incoming_bits(m, seg);
    uint32_t used = m->incoming_used[seg];
    if (used > m->incoming_stride) used = m->incoming_stride;
    for (uint32_t w = 0; w < used; w++) {
        uint64_t bits = __atomic_load_n(&incoming[w], __ATOMIC_RELAXED);
        while (bits) {
            uint32_t idx = w * 64 + (uint32_t)__builtin_ctzll(bits);
            bits &= bits - 1;
            if (idx >= max) break;
            WARM(&m->slot_tseg[idx]);
            WARM(&m->slots[idx]);
            warm_xlist(m, idx, &sink);
            WARM(&m->slot_site[idx]);
            WARM(&m->slot_stub[idx]);
            WARM(&m->slot_cond[idx]);
        }
    }
    __atomic_add_fetch(&warm_sink, sink + k, __ATOMIC_RELAXED);
}

static void evict_warm(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvJitRegion *r = &m->jit;
    if (!r->seg_words || r->too_big || !warm_on()) return; /* a full flush: nothing old to read back */
    uint64_t t0 = mach_absolute_time(), f0 = task_faults(NULL);
    uint32_t seg = hv_jit_evict_peek(r), nown;
    uint32_t *own = warm_own(m, seg, &nown);
    if (cpu->pc_state) {
        hv_big_unlock(m);
        park(cpu);
    }
    warm_read(m, seg, own, nown);
    if (cpu->pc_state) {
        unpark(cpu);
        hv_big_lock(m);
    }
    HvStats *st = hv_cpu_stats(cpu);
    uint64_t f1 = task_faults(NULL);
    st->evict_warm_ticks += mach_absolute_time() - t0;
    if (f1 >= f0) st->evict_warm_faults += f1 - f0;
}

/* The same, ahead of time: when the segment being filled is three quarters full, a thread of its own reads the next
   eviction's pages back, so no CPU waits for them at all. On the iPad (build 179) reading them back at the eviction
   still held the CPU that needed the room for up to 0.9 s at a time, when iPadOS had just squeezed the app. The read
   at the eviction stays, for whatever was compressed again since. Racing the CPUs and even the eviction itself is
   fine: it only reads, as above. */
static void *evict_ahead_main(void *arg) {
    HvMachine *m = arg;
    pthread_setname_np("hengevm evict ahead");
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0); /* off the CPUs' way, an efficiency core will do */
    pthread_mutex_lock(&m->ahead_mu);
    for (;;) {
        while (!m->ahead_req && !m->ahead_stop) pthread_cond_wait(&m->ahead_cv, &m->ahead_mu);
        if (m->ahead_stop) break;
        m->ahead_req = 0;
        pthread_mutex_unlock(&m->ahead_mu);
        uint64_t t0 = mach_absolute_time(), f0 = task_faults(NULL);
        uint32_t seg = hv_jit_evict_peek(&m->jit), nown;
        uint32_t *own = warm_own(m, seg, &nown);
        warm_read(m, seg, own, nown);
        uint64_t f1 = task_faults(NULL);
        __atomic_add_fetch(&m->stats.evict_ahead, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&m->stats.evict_ahead_ticks, mach_absolute_time() - t0, __ATOMIC_RELAXED);
        if (f1 >= f0) __atomic_add_fetch(&m->stats.evict_ahead_faults, f1 - f0, __ATOMIC_RELAXED);
        pthread_mutex_lock(&m->ahead_mu);
    }
    pthread_mutex_unlock(&m->ahead_mu);
    return NULL;
}

/* After a block is placed: is the segment being filled three quarters full, and the next eviction's pages not yet
   read back for it? */
static void evict_ahead_check(HvMachine *m) {
    HvJitRegion *r = &m->jit;
    size_t seg = r->seg_words;
    if (!seg) return;
    size_t end = __atomic_load_n(&r->end, __ATOMIC_RELAXED), used = __atomic_load_n(&r->used, __ATOMIC_RELAXED);
    if (used + seg / 4 < end) return;
    size_t last = __atomic_load_n(&m->ahead_end, __ATOMIC_RELAXED);
    if (last == end || !__atomic_compare_exchange_n(&m->ahead_end, &last, end, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    if (!warm_on()) return;
    pthread_mutex_lock(&m->ahead_mu);
    if (!m->ahead_started && !m->ahead_stop)
        m->ahead_started = pthread_create(&m->ahead_thread, NULL, evict_ahead_main, m) == 0;
    m->ahead_req = 1;
    pthread_cond_signal(&m->ahead_cv);
    pthread_mutex_unlock(&m->ahead_mu);
}

void hv_evict_ahead_stop(HvMachine *m) {
    if (!m->locks_initialized) return;
    pthread_mutex_lock(&m->ahead_mu);
    m->ahead_stop = 1;
    int started = m->ahead_started;
    pthread_cond_signal(&m->ahead_cv);
    pthread_mutex_unlock(&m->ahead_mu);
    if (started) pthread_join(m->ahead_thread, NULL);
    m->ahead_started = 0;
}
#undef WARM

/* Ask for room: an eviction, unless something wants (or the ring needs) a full flush. */
static void request_evict(HvMachine *m) {
    int none = 0;
    __atomic_compare_exchange_n(&m->flush_pending, &none, m->jit.seg_words ? HV_FLUSH_EVICT : 1, 0, __ATOMIC_SEQ_CST,
                                __ATOMIC_SEQ_CST);
}

/* Parked: not running guest code, nor using its TLB, so other CPUs need not
   wait for it (TLBIs, a flush). It catches up with requests on the way back. */
static void park(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    __atomic_store_n(&p->tlb_live, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&p->active, 0, __ATOMIC_SEQ_CST);
    hv_cpu_ack_wake(cpu); /* a CPU asleep waiting for this one's acknowledgement need not wait any more */
}

static void unpark(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    HvMachine *m = cpu->m;
    /* A flush rewrites every CPU's branch caches and their salts, taking "parked"
       to mean nobody is using them. So not back while one runs: hv_cpu_process_requests
       below may reach them, and a salt read before the flush and stored after it
       brings the entries of dropped translations back to life. */
    for (;;) {
        __atomic_store_n(&p->active, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST)) break;
        __atomic_store_n(&p->active, 0, __ATOMIC_SEQ_CST);
        pthread_mutex_lock(&m->stw_mu);
        while (m->stw_active) pthread_cond_wait(&m->stw_cv, &m->stw_mu);
        pthread_mutex_unlock(&m->stw_mu);
    }
    if (m->cpu_became_active) m->cpu_became_active();
    __atomic_store_n(&p->tlb_live, 1, __ATOMIC_SEQ_CST);
    hv_cpu_process_requests(cpu); /* what came in while it was parked */
}

static uint32_t block_flags(HvCpu *cpu) {
    uint32_t flags = cpu->el ? HV_BLOCK_EL1 : 0;
    if (cpu->el && cpu->spsel) flags |= HV_BLOCK_SPX;
    if (cpu->el && (cpu->pstate_extra & HV_PSTATE_PAN)) flags |= HV_BLOCK_PAN;
    uint32_t fpen = (cpu->cpacr_el1 >> 20) & 3;
    if (fpen == 0 || fpen == 2 || (fpen == 1 && cpu->el == 0)) flags |= HV_BLOCK_FPOFF;
    return flags;
}


/* Finding a block is lock-free (blocks are only ever added, with a release
   store, until a flush, which stops every CPU); making one takes the
   translation lock. Returns NULL if translations must be dropped first
   (m->flush_pending is set: the dispatcher does that, then tries again). */
#define hash_of hv_block_hash
#define find hv_block_find
/* HV_BLOCK_DUMP=file: every 64th (HV_BLOCK_DUMP_EVERY) translated block (guest and host words) for
   bench/hvdis.py, to see what the translator makes of real code. */
static void block_dump(const HvBlock *b, const uint32_t *code) {
    static FILE *f;
    static int on = -1;
    static uint32_t count, every = 64; /* HV_BLOCK_DUMP_EVERY: the sampling */
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (on < 0) {
        const char *path = getenv("HV_BLOCK_DUMP");
        on = path && (f = fopen(path, "wb")) != NULL;
        if (getenv("HV_BLOCK_DUMP_EVERY")) every = (uint32_t)atoi(getenv("HV_BLOCK_DUMP_EVERY"));
        if (!every) every = 1;
    }
    if (!on || __atomic_add_fetch(&count, 1, __ATOMIC_RELAXED) % every) return;
    uint64_t head[3] = {b->va, b->ninsns, 0};
    const uint32_t *w = b->code;
    uint32_t n = hv_translate_last_words();
    head[2] = n;
    pthread_mutex_lock(&mu);
    fwrite(head, 8, 3, f);
    fwrite(code, 4, b->ninsns, f);
    fwrite(w, 4, n, f);
    fflush(f);
    pthread_mutex_unlock(&mu);
}

static inline void tr_lock(HvMachine *m) {
    if (pthread_mutex_trylock(&m->tr_mu) == 0) return;
    uint64_t w0 = m->stats_interval ? mach_absolute_time() : 0;
    int got = 0;
    /* Brief user-space spin before falling back to syscalls when another CPU is mid-publish. */
    for (int spin = 1; spin <= 128 && !got; spin++) {
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
        if ((spin & 7) == 0) got = pthread_mutex_trylock(&m->tr_mu) == 0;
    }
    for (int y = 0; y < 8 && !got; y++) {
        sched_yield();
        got = pthread_mutex_trylock(&m->tr_mu) == 0;
    }
    if (!got) pthread_mutex_lock(&m->tr_mu);
    if (m->stats_interval) {
        m->stats.tr_waits++;
        m->stats.tr_wait_ticks += mach_absolute_time() - w0;
    }
}

static HvBlock *alloc_block_in_seg(HvMachine *m, uint32_t seg) {
    uint32_t c = m->seg_chunk_tail[seg];
    if (c == ~0u || m->chunk_len[c] >= m->block_chunk) {
        c = m->free_chunk_head;
        if (c == ~0u) return NULL;
        m->free_chunk_head = m->chunk_next[c];
        m->chunk_len[c] = 0;
        m->chunk_seg[c] = (uint16_t)seg;
        m->chunk_next[c] = ~0u;
        if (m->seg_chunk_head[seg] == ~0u) m->seg_chunk_head[seg] = c;
        else m->chunk_next[m->seg_chunk_tail[seg]] = c;
        m->seg_chunk_tail[seg] = c;
    }
    return &m->blocks[(size_t)c * m->block_chunk + m->chunk_len[c]++];
}

static HvBlock *lookup(HvCpu *cpu, uint64_t va, uint64_t pa, uint32_t flags, const uint32_t *code, uint32_t avail) {
    HvMachine *m = cpu->m;
    int failed = 0;
    uint32_t j = (uint32_t)((va >> 2) ^ (va >> 18) ^ ((uint64_t)flags << 13)) & ((1u << HV_JC_BITS) - 1);
    __typeof__(cpu->pc_state->jc[0]) *jc = cpu->pc_state->jc;
    HvBlock *c = jc[j].va == va ? jc[j].b : NULL;
    if (c && c->pa == pa && c->flags == flags && c->ram->page_gen[c->pg] == c->gen) return c;
    uint32_t h = hash_of(va, pa, flags);
    HvRam *ram = hv_ram_lookup(m, pa);
    uint64_t pg = (pa - ram->pa) >> HV_TLB_PAGE_BITS;
    uint32_t gen = __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE);
    HvBlock *b = find(m, h, va, pa, flags, gen);
    if (b) {
        jc[j].va = va, jc[j].b = b;
        return b;
    }

    if (m->flush_pending) goto flush_unlocked;
    /* Writes to this page must take the slow path from now on so we notice them:
       before its code is read (so a write after that, or the IC IVAU after it,
       invalidates what we make), and without the lock (it may scan every CPU's
       TLB; two CPUs doing it at once is harmless). */
    if (!__atomic_load_n(&ram->code_pages[pg], __ATOMIC_RELAXED)) {
        __atomic_store_n(&ram->code_pages[pg], 1, __ATOMIC_SEQ_CST); /* before the TLBs: see the end of tlb_fill */
        m->stats.code_protects++;
        for (int i = 0; i < m->ncpus; i++) /* in every CPU's TLB, or a write from another CPU goes unnoticed */
            if (m->cpus[i]) hv_tlb_protect_code_page(m->cpus[i], ram, pg);
        gen = __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE);
    }
    /* Translate without the lock, into this thread's buffer... */
    HvBlock nb = {.va = va, .pa = pa, .flags = flags, .gen = gen, .ram = ram, .pg = pg, .maker = cpu->index + 1, .jit_gen = __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST)};
    uint64_t t0 = m->stats_interval ? mach_absolute_time() : 0;
    uint8_t phase0 = cpu->pc_state ? cpu->pc_state->phase : 0;
    if (cpu->pc_state) __atomic_store_n(&cpu->pc_state->phase, HV_PHASE_TRANSLATE, __ATOMIC_RELAXED);
    failed = hv_translate_emit(m, &nb, code, avail) != 0;
    if (cpu->pc_state) __atomic_store_n(&cpu->pc_state->phase, phase0, __ATOMIC_RELAXED);
    if (failed) goto flush_unlocked;
    if (m->stats_interval) {
        m->stats.translate_ticks += mach_absolute_time() - t0;
        m->stats.translated_insns += nb.ninsns;
    }
    /* ...and place it in the region (space is reserved atomically, so no lock either)... */
    size_t used0 = m->jit.used;
    if (hv_translate_place(m, &nb) != 0) { /* JIT region full: make room */
        hv_translate_discard_slots(m);
        pthread_mutex_lock(&m->tr_mu);
        if (!m->jit.seg_words) m->stats.flush_full++;
        goto evict;
    }
    evict_ahead_check(m);
    if (m->gen_checks && nb.jit_gen != __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST))
        fprintf(stderr, "hengevm: cpu %u translated across a flush: gen %u to %u, placed at rx+%llx, used %llx, active %d\n", cpu->index, nb.jit_gen, m->jit_gen, (unsigned long long)(nb.code - m->jit.base) * 4, (unsigned long long)m->jit.used * 4, cpu->pc_state->active);
    block_dump(&nb, code);
    /* ...then take the lock only to publish it. */
    tr_lock(m);
    b = find(m, h, va, pa, flags, gen); /* another CPU may have just made it: ours is dropped (its space stays used until its segment is taken back) */
    if (b) {
        hv_translate_discard_slots(m);
        pthread_mutex_unlock(&m->tr_mu);
        jc[j].va = va, jc[j].b = b;
        return b;
    }
    if (m->flush_pending) {
        hv_translate_discard_slots(m);
        goto flush;
    }
    uint32_t seg = hv_translate_placed_seg();
    uint32_t tc = m->seg_chunk_tail[seg];
    if ((tc == ~0u || m->chunk_len[tc] >= m->block_chunk) && m->free_chunk_head == ~0u) {
        if (!m->jit.seg_words) m->stats.flush_full++;
        hv_translate_discard_slots(m);
        goto evict;
    }
    if (hv_translate_commit_slots(m) != 0) {
        hv_translate_discard_slots(m);
        goto evict;
    }
    b = alloc_block_in_seg(m, seg);
    *b = nb;
    m->stats.translations++;
    if (m->stats_interval) {
        m->stats.translated_words += m->jit.used - used0;
        uint32_t hv = (uint32_t)(((va >> 2) ^ flags) * 0x9e3779b97f4a7c15ull >> 40);
        uint32_t hp = (uint32_t)((((va >> 2) ^ flags) * 0x9e3779b97f4a7c15ull ^ pa * 0xc2b2ae3d27d4eb4full) >> 40);
        if (seen_va[hv >> 6] >> (hv & 63) & 1) m->stats.retrans_va++;
        if (seen_vapa[hp >> 6] >> (hp & 63) & 1) m->stats.retrans_vapa++;
        seen_va[hv >> 6] |= 1ull << (hv & 63);
        seen_vapa[hp >> 6] |= 1ull << (hp & 63);
    }
    m->nblocks++;
    b->next = m->hash[h];
    if (b->next) b->next->hash_prev = (uint32_t)(b - m->blocks) + 1;
    __atomic_store_n(&m->hash[h], b, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&m->tr_mu);
    return b;
evict:
    if (!__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST)) {
        /* Read back what the eviction will touch first (others run on), unless one is already on its way. If another
           CPU took a segment back meanwhile, there is room again: no second eviction. */
        uint64_t before = m->stats.evictions + m->stats.block_flushes;
        pthread_mutex_unlock(&m->tr_mu);
        evict_warm(cpu);
        pthread_mutex_lock(&m->tr_mu);
        if (m->stats.evictions + m->stats.block_flushes != before) goto flush;
    }
    request_evict(m);
    goto flush;
flush_unlocked:
    pthread_mutex_lock(&m->tr_mu);
    if (failed) __atomic_store_n(&m->flush_pending, 1, __ATOMIC_SEQ_CST);
flush:
    pthread_mutex_unlock(&m->tr_mu);
    hv_machine_kick_all(m);
    return NULL;
}

/* WFE. xnu's spin loops arm the exclusive monitor on the lock word (LDAXR)
   and wait for it to change; leaving for the dispatcher every time made a
   waiting CPU spin through it (a hundred thousand times a second). Wait here
   instead: the host core sleeps in its own WFE on the host copy of the word,
   which wakes when another core writes it (or at the event stream, about every
   microsecond). A request for this CPU (an interrupt, a TLBI) ends the wait, and
   so does a short timeout, so its timer and devices are seen to. With nothing
   monitored, see wfe_unmonitored. HV_WFE_SPIN: every WFE leaves at once. */

/* The host's WFE wakes at its event stream (about every microsecond on the
   Mac); if it does not come back that soon (no event stream), spin instead. */
static int host_wfe_wakes(void) {
    static int sleep_ok = -1;
    if (sleep_ok < 0) {
        __asm__ volatile("sevl; wfe" ::: "memory"); /* clear the event register */
        uint64_t t0 = mach_absolute_time();
        __asm__ volatile("wfe" ::: "memory");
        sleep_ok = mach_absolute_time() - t0 < 24 * 20;
    }
    return sleep_ok;
}

/* WFE with nothing monitored: xnu waiting for an interrupt when its next timer is
   too close to sleep for (cpu_idle's wfe_to_deadline_or_interrupt), and its delay
   loops. Leaving for the dispatcher at once made such a loop spin through it,
   ticking the timer and the devices under their locks, as fast as the host could.
   Wait here as long as the hardware would: an interrupt pending (masked or not), a
   request for this CPU and this CPU's timer firing end the wait, and the guest's
   event stream bounds it (CNTKCTL_EL1.EVNTEN; xnu asks for about a million events
   a second). The wait never leaves the block, so nothing translated can go away
   under it. HV_WFE_LEAVE: leave at once, as before. */
static int wait_for_event(HvCpu *cpu);

static uint32_t wfe_unmonitored(HvCpu *cpu) {
    cpu->pc_state->in_wait = 1;
    if (wait_for_event(cpu) && cpu->m->stats_interval) hv_cpu_stats(cpu)->wfe_idle++;
    cpu->pc_state->in_wait = 0;
    return 0;
}

/* An ISR_EL1 read that found nothing pending (sysreg.c). xnu reads it only in its idle paths, waiting for an
   interrupt: when its next timer is too close to sleep for, it polls with interrupts masked, and on this
   platform it does so without WFE, a few million reads a second through the helper on a busy iPad. The read
   takes as long as that WFE would have: it ends at once for an interrupt, a request or this CPU's timer, and
   otherwise at the guest's next event-stream tick, so a poll with a deadline of its own overshoots by at most
   that (about a microsecond). Off with HV_WFE_SPIN, HV_WFE_LEAVE or HV_ISR_NO_WAIT. */
void hv_isr_poll_wait(HvCpu *cpu) {
    static int off = -1;
    if (off < 0) off = getenv("HV_WFE_SPIN") || getenv("HV_WFE_LEAVE") || getenv("HV_ISR_NO_WAIT");
    if (off || !cpu->pc_state || cpu->m->big_lock_on) return;
    cpu->pc_state->in_wait = 1;
    if (wait_for_event(cpu) && cpu->m->stats_interval) hv_cpu_stats(cpu)->isr_waits++;
    cpu->pc_state->in_wait = 0;
}

/* Returns 0 at once if a line is up, else 1 once it has waited. */
static int wait_for_event(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    if (p->irq_line || p->fiq_line) return 0;
    uint64_t now = mach_absolute_time();
    /* The next event: a transition of virtual count bit EVNTI, 0 to 1, or 1 to 0
       with EVNTDIR. Without the event stream, as if it ran at xnu's rate. */
    uint64_t k = cpu->cntkctl_el1;
    uint32_t bit = (k & 4) ? (uint32_t)(k >> 4) & 15 : 4;
    uint64_t period = 2ull << bit, at = (k & 8) ? 0 : period >> 1;
    uint64_t gap = (at - (now - cpu->cntvoff)) & (period - 1);
    uint64_t until = now + (gap ? gap : period);
    uint64_t due = cpu->timer_due;
    for (;;) {
        /* Whoever raises a line or asks for this CPU also sends a host SEV, which ends the WFE below. */
        if (p->irq_line || p->fiq_line || __atomic_load_n(&cpu->exit_req, __ATOMIC_RELAXED)) break;
        if (due && now >= due) {
            if (m->timer_tick) cpu->timer_due = m->timer_tick(m, cpu); /* its line, for the ISR_EL1 read after */
            break;
        }
        if (now >= until) break;
        if (host_wfe_wakes()) __asm__ volatile("wfe" ::: "memory");
        else __asm__ volatile("yield" ::: "memory");
        now = mach_absolute_time();
    }
    return 1;
}

static uint32_t wfe(HvCpu *cpu) {
    static int spin = -1, leave = -1;
    if (spin < 0) spin = getenv("HV_WFE_SPIN") != NULL;
    if (leave < 0) leave = getenv("HV_WFE_LEAVE") != NULL;
    uint64_t va = cpu->excl_addr;
    uint32_t size = cpu->excl_size;
    /* The big lock (debugging) lets no other CPU run while this one waits in place. */
    if (!spin && !leave && va == ~0ull && cpu->pc_state && !cpu->m->big_lock_on) return wfe_unmonitored(cpu);
    const HvTlbEntry *e = hv_tlb_ent(cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), hv_tlb_table(cpu, cpu->el));
    uint64_t page = va & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    if (spin || va == ~0ull || (size != 1 && size != 2 && size != 4 && size != 8) || (va & (size - 1)) ||
        e->read_tag == HV_TLB_INVALID || e->read_tag + HV_TLB_ADJ != page) {
        __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_RELAXED); /* let another CPU run: the dispatcher's way */
        return 0;
    }
    const void *host = (const void *)(uintptr_t)(va + (uint64_t)e->addend);
    uint64_t want = cpu->excl_val[0] & (size == 8 ? ~0ull : (1ull << (8 * size)) - 1);
    int sleep_ok = host_wfe_wakes();
    uint64_t deadline = mach_absolute_time() + 24 * 50; /* 50 us at 24 MHz */
    if (cpu->m->stats_interval) hv_cpu_stats(cpu)->wfe_waits++;
    if (cpu->pc_state) cpu->pc_state->in_wait = 1;
    for (;;) {
        uint64_t v;
        switch (size) { /* LDAXR arms the host monitor too, so the WFE below wakes on a write */
        case 1: { uint32_t w; __asm__ volatile("ldaxrb %w0, [%1]" : "=r"(w) : "r"(host) : "memory"); v = w; break; }
        case 2: { uint32_t w; __asm__ volatile("ldaxrh %w0, [%1]" : "=r"(w) : "r"(host) : "memory"); v = w; break; }
        case 4: { uint32_t w; __asm__ volatile("ldaxr %w0, [%1]" : "=r"(w) : "r"(host) : "memory"); v = w; break; }
        default: __asm__ volatile("ldaxr %0, [%1]" : "=r"(v) : "r"(host) : "memory"); break;
        }
        if (v != want || __atomic_load_n(&cpu->exit_req, __ATOMIC_RELAXED)) break;
        if (mach_absolute_time() >= deadline) {
            __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_RELAXED);
            break;
        }
        if (sleep_ok) __asm__ volatile("wfe" ::: "memory");
        else __asm__ volatile("yield" ::: "memory");
    }
    if (cpu->pc_state) cpu->pc_state->in_wait = 0;
    __asm__ volatile("clrex" ::: "memory");
    return 0;
}

/* After an SVC or ERET, the block the CPU goes to next, if the dispatcher has
   nothing to do first: no request, interrupt or timer due, no flush, and the
   block in this CPU's indirect-branch cache for the new state. hv_helper then
   resumes there instead of leaving (a hundred thousand round trips a second). */
static void *fast_resume(HvCpu *cpu) {
    static int off = -1; /* HV_NO_FAST_RESUME: every exception and return goes through the dispatcher */
    if (off < 0) off = getenv("HV_NO_FAST_RESUME") != NULL;
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    if (off || !m->chain || m->trace || m->log >= 2 || !p || cpu->pc == m->stop_pc || cpu->pc == m->stop_pc2 || cpu->halted || cpu->off) { if (m->stats_interval) hv_cpu_stats(cpu)->fr_fail[0]++; return NULL; }
    if (__atomic_load_n(&cpu->exit_req, __ATOMIC_RELAXED) || __atomic_load_n(&m->flush_pending, __ATOMIC_RELAXED) ||
        __atomic_load_n(&m->stw_active, __ATOMIC_RELAXED)) {
        if (m->stats_interval) hv_cpu_stats(cpu)->fr_fail[1]++;
        return NULL;
    }
    if ((p->irq_line && !(cpu->daif & HV_PSTATE_I)) || (p->fiq_line && !(cpu->daif & HV_PSTATE_F))) { if (m->stats_interval) hv_cpu_stats(cpu)->fr_fail[2]++; return NULL; }
    if (cpu->timer_due && mach_absolute_time() >= cpu->timer_due) { if (m->stats_interval) hv_cpu_stats(cpu)->fr_fail[3]++; return NULL; }
    uint32_t flags = block_flags(cpu);
    int kernel = flags & HV_BLOCK_EL1;
    uint64_t va = cpu->pc;
    if ((int)((va >> 55) & 1) != kernel || (va & 3)) return NULL;
    uint64_t tag = va ^ cpu->ijc_salt[kernel];
    uint64_t *ent = p->ijc + (size_t)(flags & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8) + (size_t)hv_ijc_index(tag) * 2;
    void *code = ent[0] == tag ? (void *)(uintptr_t)ent[1] : ent[2] == tag ? (void *)(uintptr_t)ent[3] : NULL;
    if (!code) code = hv_ijc_resolve(cpu, va, flags); /* made already but not cached: cache it */
    if (code) {
        cpu->exit_reason = HV_EXIT_BRANCH;
        if (m->stats_interval) hv_cpu_stats(cpu)->fast_resumes++;
    } else if (m->stats_interval) hv_cpu_stats(cpu)->fr_fail[4]++;
    return code;
}

/* --stats: MRS/MSR/SYS by op0:op1:CRn:CRm:op2 this interval, in this CPU's own table (reads low, writes high 32 bits).
   print_stats takes the counts out of every CPU's. */
static void count_reg(HvCpu *cpu, const HvHelperInfo *info) {
    HvPerCpu *p = cpu->pc_state;
    if (!p) return;
    uint64_t *h = p->reg_hist;
    if (!h) {
        if (!(h = calloc(65536, sizeof *h))) return;
        __atomic_store_n(&p->reg_hist, h, __ATOMIC_RELEASE);
    }
    h[(info->insn >> 5) & 0xffff] += info->op == HV_OP_MRS ? 1 : 1ull << 32;
    if (cpu->m->spike && info->op == HV_OP_MSR && ((info->insn >> 5) & 0xffff) == (3 << 14 | 12 << 7 | 11 << 3 | 5)) /* ICC_SGI1R_EL1 */
        hv_spike_sample(cpu, HV_SPIKE_SEND, info->pc);
    /* Which guest instruction it was. Only this CPU writes its table, and it starts afresh once print_stats has
       read it: what this CPU counts in between is lost (it is for finding the hot spots, not for totals). */
    HvRegSite *t = p->reg_sites;
    if (!t) {
        if (!(t = calloc(HV_REG_SITES, sizeof *t))) return;
        __atomic_store_n(&p->reg_sites, t, __ATOMIC_RELEASE);
    }
    uint32_t gen = __atomic_load_n(&cpu->m->reg_site_gen, __ATOMIC_RELAXED);
    if (p->reg_site_gen != gen) {
        for (int i = 0; i < HV_REG_SITES; i++) __atomic_store_n(&t[i].pc, 0, __ATOMIC_RELAXED);
        p->reg_site_gen = gen;
    }
    uint32_t reg = (info->insn >> 5) & 0xffff;
    if (info->op == HV_OP_MSR) reg |= 1u << 16;
    else if (info->op == HV_OP_SYS) reg |= 2u << 16;
    uint32_t slot = (uint32_t)((info->pc >> 2) * 0x9e3779b97f4a7c15ull >> 56);
    for (int k = 0; k < 8; k++) {
        HvRegSite *s = &t[(slot + k) % HV_REG_SITES];
        uint64_t at = __atomic_load_n(&s->pc, __ATOMIC_RELAXED);
        if (at == info->pc) {
            __atomic_store_n(&s->n, s->n + 1, __ATOMIC_RELAXED);
            return;
        }
        if (!at) {
            s->reg = reg;
            __atomic_store_n(&s->n, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&s->pc, info->pc, __ATOMIC_RELEASE);
            return;
        }
    }
}

/* Could this TLBI (just done) change the mapping of pc's page? A page or range
   containing it, anything wider than one address space, or one address space's
   all when pc is a user address. */
static int tlbi_may_hit(HvCpu *cpu, uint32_t insn, uint64_t pc) {
    uint32_t op1 = (insn >> 16) & 7, crm = (insn >> 8) & 0xf, op2 = (insn >> 5) & 7;
    int rt = insn & 0x1f;
    uint64_t xt = rt == 31 ? 0 : cpu->x[rt];
    uint64_t page = pc & 0x00ffffffffffc000ull;
    if (op1 != 0) return 1;
    if ((crm == 1 || crm == 3 || crm == 7) && (op2 & 1)) { /* one page */
        uint64_t va = (uint64_t)((int64_t)((xt & 0xfffffffffffull) << 20) >> 8);
        return (va & 0x00ffffffffffc000ull) == page;
    }
    if ((crm == 2 || crm == 5 || crm == 6) && (op2 & 1)) { /* a range */
        uint32_t tg = (xt >> 46) & 3;
        int shift = tg == 1 ? 12 : tg == 2 ? 14 : tg == 3 ? 16 : 0;
        if (!shift) return 1;
        uint64_t pages = (((xt >> 39) & 31) + 1) << (5 * ((xt >> 44) & 3) + 1);
        uint64_t va = (uint64_t)((int64_t)((xt & 0x1fffffffffull) << (64 - 37)) >> (64 - 37 - shift)) & 0x00ffffffffffffffull;
        uint64_t len = pages << shift;
        return page + (1ull << HV_TLB_PAGE_BITS) > va && page < va + len;
    }
    if ((crm == 1 || crm == 3 || crm == 7) && op2 == 2) return !((pc >> 55) & 1); /* ASIDE1: user pages */
    return 1; /* VMALLE1 and the rest */
}

static uint32_t helper(HvCpu *cpu, const HvHelperInfo *info_in);

/* Blocks call this through hv_helper_entry. Returns 1 to leave the block. */
uint32_t hv_helper(HvCpu *cpu, const HvHelperInfo *info_in) {
    HvPerCpu *pcs = cpu->pc_state;
    if (pcs) __atomic_store_n(&pcs->phase, HV_PHASE_HELPER, __ATOMIC_RELAXED);
    uint32_t r = helper(cpu, info_in);
    if (pcs) __atomic_store_n(&pcs->phase, HV_PHASE_RUN, __ATOMIC_RELAXED);
    /* An exception just taken (an abort, an undefined instruction, a trap): its
       vector's block, as after an SVC. */
    if (r && cpu->exit_reason == HV_EXIT_EXCEPTION) {
        void *code = fast_resume(cpu);
        if (code) {
            cpu->helper_ret = (uint64_t)(uintptr_t)code;
            return 0;
        }
    }
    return r;
}

static uint32_t helper(HvCpu *cpu, const HvHelperInfo *info_in) {
    HvHelperInfo info_copy = *info_in;
    info_copy.op &= 0xff; /* the rest: hv_helper_thunk's refill flags */
    const HvHelperInfo *info = &info_copy;
    if (info->op < 12 && cpu->m->stats_interval) hv_cpu_stats(cpu)->helper[info->op]++;
    if (cpu->m->stats_interval && (info->op == HV_OP_MRS || info->op == HV_OP_MSR || info->op == HV_OP_SYS)) count_reg(cpu, info);
    switch (info->op) {
    case HV_OP_MEM:
        return hv_mem_emulate(cpu, info->insn, info->pc);
    case HV_OP_STREAM: {
        uint32_t index = info->insn >> 10; /* register + 1, or zero for direct pointers */
        uint64_t offset = index ? cpu->x[index - 1] : 0;
        hv_tlb_stream_pair(cpu, cpu->x[info->insn & 31] + offset, cpu->x[(info->insn >> 5) & 31] + offset);
        return 0;
    }
    case HV_OP_VIMAGE_PROFILE:
    case HV_OP_VIMAGE_FORMAT:
    case HV_OP_VIMAGE_INFO:
        hv_vimage_observe(cpu, info->pc, info->insn, info->op);
        return 0;
    case HV_OP_NATIVE:
        return hv_native_call(cpu, info->pc, info->insn);
    case HV_OP_FS_GETATTR:
        hv_shared_getattr(cpu, info->pc, info->insn);
        return 0;
    case HV_OP_FS_SETATTR:
        hv_shared_setattr(cpu, info->pc, info->insn);
        return 0;
    case HV_OP_MRS:
        return hv_sysreg_mrs(cpu, info->insn, info->pc);
    case HV_OP_MSR:
        return hv_sysreg_msr(cpu, info->insn, info->pc);
    case HV_OP_SYS: {
        uint32_t r = hv_sysreg_sys(cpu, info->insn, info->pc);
        if (!r && ((info->insn >> 12) & 0xf) == 8 && tlbi_may_hit(cpu, info->insn, info->pc)) {
            cpu->pc = info->pc + 4; /* the block carries on otherwise: leave, to fetch the rest anew */
            return 1;
        }
        return r;
    }
    case HV_OP_EXCEPTION: {
        return hv_exception_insn(cpu, info->insn, info->pc); /* SVC: see hv_helper */
    }
    case HV_OP_COMPAT:
        cpu->x[8] = (cpu->nzcv & (1u << 30)) == 0;
        if (cpu->m->compat_apply) cpu->m->compat_apply(cpu);
        return 0;
    case HV_OP_ERET: {
        hv_eret(cpu);
        void *code = fast_resume(cpu);
        if (code) {
            cpu->helper_ret = (uint64_t)(uintptr_t)code;
            return 0;
        }
        return 1;
    }
    case HV_OP_FPTRAP:
        hv_raise_sync(cpu, HV_EC_FP_ACCESS, 1u << 24 | 0xeu << 20, 0, info->pc);
        return 1;
    case HV_OP_CLREX:
        cpu->excl_addr = ~0ull;
        return 0;
    case HV_OP_WFI:
        cpu->pc = info->pc + 4;
        cpu->exit_reason = HV_EXIT_WFI;
        return 1;
    case HV_OP_WFE:
        return wfe(cpu);
    case HV_OP_UNDEF:
    default:
        hv_raise_undef(cpu, info->pc);
        return 1;
    }
}

/* Debugging: EL0 is running a block translated from kernel code. Which block, and how did we get here? */
void hv_debug_el0_in_kernel(HvCpu *cpu, const char *what) {
    {
        {
            HvMachine *m = cpu->m;
            HvPerCpu *p = &m->percpu[cpu->index];
            uint32_t *host = (uint32_t *)(uintptr_t)cpu->helper_ret; /* the block's blr into hv_helper_entry */
            HvBlock *b = hv_block_at(m, host);
            int lo = b ? (int)(b - m->blocks) : 0;
            fprintf(stderr, "hengevm: el0 runs kernel code: block %llx flags %u (index %d of %d), flushes %llu, last stub %llx, "
                            "miss site %llx\n  recent:", b ? (unsigned long long)b->va : 0ull, b ? b->flags : 0, lo, m->nblocks,
                    (unsigned long long)m->stats.block_flushes, (unsigned long long)cpu->last_stub,
                    (unsigned long long)cpu->miss_site);
            for (int k = 15; k >= 0; k--) fprintf(stderr, " %llx", (unsigned long long)p->recent[(p->nrecent - 1 - k) & 15]);
            fprintf(stderr, "\n  (%s) cpu %u el changes, oldest first:\n", what, cpu->index);
            for (int k = 15; k >= 0; k--) {
                uint32_t i = (p->nelchg - 1 - k) & 15;
                if (p->elchg[i].kind == 9)
                    fprintf(stderr, "    eret at %llx from el%u to %llx spsr %llx\n", (unsigned long long)p->elchg[i].from,
                            p->elchg[i].el, (unsigned long long)p->elchg[i].to, (unsigned long long)p->elchg[i].spsr);
                else
                    fprintf(stderr, "    exception type %u esr %llx from el%u pc %llx (spsr %llx)\n", p->elchg[i].kind,
                            (unsigned long long)p->elchg[i].to, p->elchg[i].el,
                            (unsigned long long)p->elchg[i].from, (unsigned long long)p->elchg[i].spsr);
            }
        }
    }
}

/* What the CPUs noted while interrupts came at HV_SPIKE_IRQS a second or more, most frequent first. The addresses are the
   guest's own: user code's shared cache slide shows in the system call's own address (its place in the page is known),
   the kernel's in vbar. */
static void print_spike(HvMachine *m) {
    static HvSpikeSample all[HV_MAX_CPUS * HV_SPIKE_SLOTS];
    int nall = 0;
    uint32_t total = 0, lost = 0, gen = m->spike_gen;
    for (int i = 0; i < m->ncpus; i++) {
        HvPerCpu *p = &m->percpu[i];
        const HvSpikeSample *t = __atomic_load_n(&p->spike, __ATOMIC_ACQUIRE);
        if (!t || p->spike_gen != gen) continue;
        lost += p->spike_lost;
        for (int k = 0; k < HV_SPIKE_SLOTS; k++) {
            uint32_t n = __atomic_load_n(&t[k].n, __ATOMIC_ACQUIRE);
            if (!n) continue;
            total += n;
            int j = 0;
            while (j < nall && (all[j].call != t[k].call || memcmp(all[j].at, t[k].at, sizeof all[j].at) || strncmp(all[j].name, t[k].name, sizeof all[j].name))) j++;
            if (j == nall) all[nall] = t[k], all[nall++].n = 0;
            all[j].n += n;
        }
    }
    __atomic_store_n(&m->spike_gen, gen + 1, __ATOMIC_RELAXED);
    if (!total) return;
    fprintf(stderr, "   interrupt spike: about %llu system calls and interrupts sent (1 in %d noted: %u, %u of them not kept); kernel vbar %llx\n",
            (unsigned long long)(total + lost) * HV_SPIKE_EVERY, HV_SPIKE_EVERY, total + lost, lost, (unsigned long long)m->cpus[0]->vbar_el1);
    for (int k = 0; k < 12; k++) {
        int bi = -1;
        for (int j = 0; j < nall; j++)
            if (all[j].n && (bi < 0 || all[j].n > all[bi].n)) bi = j;
        if (bi < 0) break;
        fprintf(stderr, "    %4.1f%% %.23s", 100.0 * all[bi].n / (total + lost), all[bi].name);
        if (all[bi].call == HV_SPIKE_SEND) fprintf(stderr, " wakes another CPU:");
        else fprintf(stderr, " call %d:", all[bi].call);
        for (int i = 0; i < HV_SPIKE_FRAMES && all[bi].at[i]; i++) fprintf(stderr, " %llx", (unsigned long long)all[bi].at[i]);
        fputc('\n', stderr);
        all[bi].n = 0;
    }
}

/* WFI: sleep until an interrupt is pending (masked or not), the next
   timer event, or the board's fallback poll. WFI may complete early. */
static int wait_for_interrupt(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    uint64_t deadline = cpu->timer_due = m->tick ? m->tick(m, cpu) : 0;
    HvPerCpu *p = cpu->pc_state;
    if (p->irq_line || p->fiq_line) return 0;
    if (!m->tick) return -1; /* nothing could ever wake us */
    uint64_t t0 = mach_absolute_time();
    /* CPU 0 polls the devices after sampling its timer. If that work
       took us past the deadline, refresh the line immediately. Only a
       missing deadline can use the full polling interval by default. */
    if (deadline && t0 >= deadline) {
        cpu->timer_due = m->tick(m, cpu);
        return 0;
    }
    /* Parking, spinning, and waiting for the wake mutex all consume the
       same budget. Convert to a relative timeout only at the actual wait. */
    uint64_t limit = (m->idle_poll_ms ? m->idle_poll_ms : 10) * 24000ull; /* 24 MHz */
    if (!deadline || deadline - t0 > limit) deadline = t0 + limit;
    /* Sleep until the next timer event or until a device thread has work for us. */
    hv_big_unlock(m); /* let the other CPUs run while this one sleeps */
    park(cpu);
    /* A thread on another CPU often has something for this one microseconds later
       (a pipe, a Mach message: macOS is made of these), and waking a sleeping host
       thread takes far longer than that: watch for it a little first. HV_WFI_SPIN: microseconds. */
    int spin_us = hv_knob[HV_K_WFI_SPIN];
    if (spin_us > 0) {
        int sleep_ok = host_wfe_wakes();
        uint64_t until = t0 + (uint64_t)spin_us * 24;
        if (until > deadline) until = deadline;
        for (;;) {
            uint32_t v;
            __asm__ volatile("ldaxr %w0, [%1]" : "=r"(v) : "r"(&p->wake_pending) : "memory"); /* a store to it wakes the WFE */
            if (v || mach_absolute_time() >= until) break;
            if (sleep_ok) __asm__ volatile("wfe" ::: "memory");
            else __asm__ volatile("yield" ::: "memory");
        }
        __asm__ volatile("clrex" ::: "memory");
    }
    if (hv_wfi_on_address()) {
        __atomic_store_n(&p->sleeping, HV_SLEEP_ADDRESS, __ATOMIC_SEQ_CST); /* before looking at wake_pending: see hv_cpu_wake */
        if (!__atomic_load_n(&p->wake_pending, __ATOMIC_SEQ_CST)) {
            uint64_t now = mach_absolute_time();
            if (now < deadline) hv_wfi_sleep_on_address(p, deadline - now);
        }
        __atomic_store_n(&p->sleeping, HV_SLEEP_NONE, __ATOMIC_SEQ_CST);
        __atomic_store_n(&p->wake_pending, 0, __ATOMIC_SEQ_CST);
    } else {
        pthread_mutex_lock(&p->wake_mu);
        __atomic_store_n(&p->sleeping, HV_SLEEP_CONDVAR, __ATOMIC_SEQ_CST); /* before looking at wake_pending: see hv_cpu_wake */
        uint64_t now = mach_absolute_time();
        if (!__atomic_load_n(&p->wake_pending, __ATOMIC_SEQ_CST) && now < deadline) {
            struct timespec ts = {0, (long)(deadline - now) * 1000 / 24};
            pthread_cond_timedwait_relative_np(&p->wake_cv, &p->wake_mu, &ts);
        }
        __atomic_store_n(&p->sleeping, HV_SLEEP_NONE, __ATOMIC_SEQ_CST);
        __atomic_store_n(&p->wake_pending, 0, __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&p->wake_mu);
    }
    unpark(cpu);
    hv_qos_check(cpu);
    hv_big_lock(m);
    hv_cpu_stats(cpu)->wfi++;
    hv_cpu_stats(cpu)->wfi_ticks += mach_absolute_time() - t0;
    cpu->timer_due = m->tick(m, cpu);
    return 0;
}

/* --profile: which guest blocks the sampled host PCs were in (hv_block_at). */
static void print_profile(HvMachine *m) {
    enum { SLOTS = 4096 };
    static struct { uint64_t va; uint32_t flags, n, ninsns; } top[SLOTS];
    memset(top, 0, sizeof top);
    uint32_t total = 0, outside = 0;
    static struct { const char *name; uint32_t n; } fn[64];
    static struct { uint32_t off, n; } run_off[256];
    int nfn = 0, nrun = 0;
    uint32_t head = __atomic_load_n(&m->prof_head, __ATOMIC_ACQUIRE);
    if (head - m->prof_tail > HV_PROF_RING) m->prof_tail = head - HV_PROF_RING;
    for (; m->prof_tail != head; m->prof_tail++) {
        uint32_t *pc = (uint32_t *)(uintptr_t)m->prof[m->prof_tail & (HV_PROF_RING - 1)];
        total++;
        HvBlock *b = pc >= m->jit.base && pc < m->jit.base + hv_jit_extent(&m->jit) ? hv_block_at(m, pc) : NULL;
        if (!b) {
            outside++;
            Dl_info di;
            const char *name = dladdr(pc, &di) && di.dli_sname ? di.dli_sname : "?";
            static const char *detail;
            if (!detail) detail = getenv("HV_PROF_FN") ? getenv("HV_PROF_FN") : "run";
            if (!strcmp(name, detail)) { /* per-offset detail for one function (HV_PROF_FN, default the dispatcher loop) */
                uint32_t off = (uint32_t)((uint8_t *)pc - (uint8_t *)di.dli_saddr);
                int r = 0;
                while (r < nrun && run_off[r].off != off) r++;
                if (r == nrun && nrun < 256) { run_off[nrun].off = off; run_off[nrun++].n = 0; }
                if (r < nrun) run_off[r].n++;
            }
            int k = 0;
            while (k < nfn && strcmp(fn[k].name, name)) k++;
            if (k == nfn && nfn < 64) { fn[nfn].name = name; fn[nfn++].n = 0; }
            if (k < nfn) fn[k].n++;
            continue;
        }
        uint32_t h = (uint32_t)((b->va >> 2) ^ b->flags) & (SLOTS - 1);
        int probes = 0;
        while (top[h].n && (top[h].va != b->va || top[h].flags != b->flags) && ++probes < 64) h = (h + 1) & (SLOTS - 1);
        if (probes == 64) continue; /* table full: the block is too cold to make the list anyway */
        top[h].va = b->va;
        top[h].flags = b->flags;
        top[h].ninsns = b->ninsns;
        top[h].n++;
    }
    if (!total) return;
    fprintf(stderr, "  profile: %u samples, %.0f%% outside translated code:", total, 100.0 * outside / total);
    for (int k = 0; k < 10; k++) {
        int best = -1;
        for (int i = 0; i < nfn; i++)
            if (fn[i].n && (best < 0 || fn[i].n > fn[best].n)) best = i;
        if (best < 0) break;
        fprintf(stderr, " %s %.1f%%", fn[best].name, 100.0 * fn[best].n / total);
        fn[best].n = 0;
    }
    fprintf(stderr, "\n  %s+:", getenv("HV_PROF_FN") ? getenv("HV_PROF_FN") : "run");
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < nrun; i++)
            if (run_off[i].n && (best < 0 || run_off[i].n > run_off[best].n)) best = i;
        if (best < 0) break;
        fprintf(stderr, " %#x:%.1f%%", run_off[best].off, 100.0 * run_off[best].n / total);
        run_off[best].n = 0;
    }
    fprintf(stderr, "\n");
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < SLOTS; i++)
            if (top[i].n && (best < 0 || top[i].n > top[best].n)) best = i;
        if (best < 0 || top[best].n * 200 < total) break;
        fprintf(stderr, "    %5.1f%%  %llx el%u (%u insns)\n", 100.0 * top[best].n / total,
                (unsigned long long)top[best].va, top[best].flags & HV_BLOCK_EL1, top[best].ninsns);
        top[best].n = 0;
    }
}

/* The guest kernel's version string (it names the macOS build), looked for in the guest RAM 64 MB either side of the
   kernel's exception vectors: iBoot loads the kernelcache in one piece. With the vectors' address, which gives the
   kernel's slide. */
static void log_guest_kernel(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvWalk w;
    hv_mmu_walk(cpu, cpu->vbar_el1, HV_ACC_READ, 1, &w);
    if (w.fsc) return;
    static const char key[] = "Darwin Kernel Version ";
    for (int i = 0; i < m->nram; i++) {
        const HvRam *r = &m->ram[i];
        if (w.pa < r->pa || w.pa - r->pa >= r->size || !r->host) continue;
        uint64_t at = w.pa - r->pa, span = 64ull << 20;
        uint64_t lo = at > span ? at - span : 0, hi = r->size - at > span ? at + span : r->size;
        const uint8_t *p = memmem(r->host + lo, hi - lo, key, sizeof key - 1);
        size_t n = 0;
        while (p && n < 240 && p + n < r->host + hi && p[n] >= ' ' && p[n] < 0x7f) n++;
        if (p) fprintf(stderr, "hengevm: guest kernel: %.*s (vectors at %llx)\n", (int)n, (const char *)p, (unsigned long long)cpu->vbar_el1);
        else fprintf(stderr, "hengevm: guest kernel: no version string near its vectors (at %llx)\n", (unsigned long long)cpu->vbar_el1);
        return;
    }
}

/* The host's memory pressure level as it changes (DISPATCH_MEMORYPRESSURE_*), for the stats; logged when it changes. */
static int pressure_level = DISPATCH_MEMORYPRESSURE_NORMAL, pressure_changes;

static const char *pressure_name(int level) {
    return level & DISPATCH_MEMORYPRESSURE_CRITICAL ? "critical" : level & DISPATCH_MEMORYPRESSURE_WARN ? "warning" : "normal";
}

static void watch_pressure(void) {
    static dispatch_source_t src;
    if (src) return;
    src = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                                 DISPATCH_MEMORYPRESSURE_NORMAL | DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
                                 dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    if (!src) return;
    dispatch_source_set_event_handler(src, ^{
        int level = (int)dispatch_source_get_data(src);
        __atomic_store_n(&pressure_level, level, __ATOMIC_RELAXED);
        __atomic_fetch_add(&pressure_changes, 1, __ATOMIC_RELAXED);
        fprintf(stderr, "hengevm: host memory pressure: %s\n", pressure_name(level));
    });
    dispatch_resume(src);
}

static void print_stats(HvCpu *cpu) {
    /* This uses floating point, and the host FP registers hold the guest's state. */
    hv_fp_leave(cpu);
    uint64_t zero = 0;
    __asm__ volatile("msr fpcr, %0" ::"r"(zero));
    HvMachine *m = cpu->m;
    HvStats *last = &m->last_stats;
    uint64_t now = mach_absolute_time();
    if (!m->stats_start) {
        m->stats_start = m->stats_last = now;
        m->stats_last_busy = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        hv_stats_total(m, last);
    }
    if (now - m->stats_last < (uint64_t)m->stats_interval * 24000000ull) {
        hv_fp_enter(cpu);
        return;
    }
    double dt = (double)(now - m->stats_last) / 24e6;
    static HvStats total; /* only CPU 0 prints */
    hv_stats_total(m, &total);
    HvStats *s = &total;
    hv_native_report(&s->native, &last->native);
#define RATE(f) ((double)(s->f - last->f) / dt)
    fprintf(stderr,
            "stats %5.0fs: blocks %.2fM/s, translated %.0f/s (again: va %.0f%% va+pa %.0f%%; %.0f%% of time, %.1f insns, %.1fx), slow mem %.0fK/s, mrs %.0fK/s msr %.0fK/s sys %.0fK/s, "
            "exc %.0f/s irq %.0f/s, tlb flush %.0f/s, fetch walks %.0fK/s, wfi %.0f/s (%.0f%% idle), flushes %.0f/s (smc %.0f ic %.0f full %.0f), blocks held %d (%.0f MB, %llu full flushes, %llu evictions: %.0f ms (blocks %.0f, exits %.0f, icache %.0f), %.0fK blocks dropped, %.0fK exits unchained, %.0fK through slot alone, %llu page faults (%llu in caches and blocks, %llu in slots); read back first in %.0f ms with %llu page faults, ahead %llu times in %.0f ms with %llu page faults), chained %.0f/s ijc fills %.0fK/s resets %.0f/s, el%u pc %llx\n",
            (double)(now - m->stats_start) / 24e6, RATE(blocks) / 1e6, RATE(translations), 100.0 * RATE(retrans_va) / (RATE(translations) + 1e-9), 100.0 * RATE(retrans_vapa) / (RATE(translations) + 1e-9), 100.0 * (double)(s->translate_ticks - last->translate_ticks) / (double)(now - m->stats_last), RATE(translated_insns) / (RATE(translations) + 1e-9), RATE(translated_words) / (RATE(translated_insns) + 1e-9), RATE(helper[HV_OP_MEM]) / 1e3,
            RATE(helper[HV_OP_MRS]) / 1e3, RATE(helper[HV_OP_MSR]) / 1e3, RATE(helper[HV_OP_SYS]) / 1e3,
            RATE(exceptions), RATE(interrupts), RATE(tlb_flushes), RATE(fetch_walks) / 1e3, RATE(wfi),
            100.0 * (double)(s->wfi_ticks - last->wfi_ticks) / (double)(now - m->stats_last), RATE(block_flushes), RATE(flush_smc),
            RATE(flush_ic), RATE(flush_full), m->nblocks, (double)hv_jit_extent(&m->jit) * 4 / (1 << 20), (unsigned long long)s->flush_full,
            (unsigned long long)s->evictions, (double)s->evict_ticks / 24e3, (double)s->evict_phase[0] / 24e3, (double)s->evict_phase[1] / 24e3, (double)s->evict_phase[2] / 24e3, (double)s->evict_blocks / 1e3, (double)s->evict_unchained / 1e3, (double)s->evict_slot_only / 1e3, (unsigned long long)s->evict_faults, (unsigned long long)s->evict_phase_faults[0], (unsigned long long)s->evict_phase_faults[1], (double)s->evict_warm_ticks / 24e3, (unsigned long long)s->evict_warm_faults, (unsigned long long)s->evict_ahead, (double)s->evict_ahead_ticks / 24e3, (unsigned long long)s->evict_ahead_faults, RATE(chained), RATE(ijc_fills) / 1e3, RATE(ijc_resets), cpu->el,
            (unsigned long long)cpu->pc);
    {
        double tot = 0;
        for (int k = 0; k < 6; k++) tot += RATE(why[k]);
        /* How much of the interval the CPU thread actually ran: below 100% means the host took it away. */
        uint64_t busy = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        if (busy >= m->stats_last_busy)
            fprintf(stderr, "  cpu thread ran %.0f%% of the interval\n", (double)(busy - m->stats_last_busy) / (dt * 1e7));
        m->stats_last_busy = busy;
        {
            /* What the host did to this process's memory: pages it compressed (or swapped), and faults to bring pages
               back or map them again. Guest RAM and the code region both; the code region not if wired. */
            static HvHostMem last;
            HvHostMem h;
            hv_host_mem(&h);
            if (last.faults && h.faults >= last.faults && h.decompressions >= last.decompressions && h.swapins >= last.swapins)
                fprintf(stderr, "  host memory: %.0f MB resident, %.0f MB compressed, footprint %.0f MB; %.0f faults/s, %.0f pageins/s; "
                                "code region %s; %.0f decompressions/s, %.1f MB/s swapped in; graphics %.0f MB (%.0f compressed), anonymous %.0f MB\n",
                        h.resident / 1048576.0, h.compressed / 1048576.0, h.footprint / 1048576.0, (double)(h.faults - last.faults) / dt,
                        (double)(h.pageins - last.pageins) / dt, m->jit.wired ? "wired" : "not wired",
                        (double)(h.decompressions - last.decompressions) / dt, (double)(h.swapins - last.swapins) / dt / 1048576.0,
                        h.graphics / 1048576.0, h.graphics_compressed / 1048576.0, h.internal / 1048576.0);
            last = h;
            /* The whole host: is the room the guest's RAM lost taken by the file cache, by wired memory (another app's
               graphics, say), or by the compressor itself; and how hard the host is compressing, with its memory
               pressure level. With the guest's disk traffic (the host caches what the guest writes; its reads too with HV_READ_CACHE=1). */
            static HvSysMem lsys;
            static uint64_t lread, lwritten;
            HvSysMem y;
            uint64_t rd = __atomic_load_n(&hv_disk_read_bytes, __ATOMIC_RELAXED), wr = __atomic_load_n(&hv_disk_written_bytes, __ATOMIC_RELAXED);
            if (hv_sys_mem(&y) == 0) {
                if (lsys.wired && y.compressions >= lsys.compressions && y.decompressions >= lsys.decompressions && y.swapouts >= lsys.swapouts && y.swapins >= lsys.swapins)
                    fprintf(stderr, "  host system: %.0f MB free, file cache %.0f MB, wired %.0f MB, compressor %.0f MB holding %.0f MB; "
                                    "%.0f compressions/s, %.0f decompressions/s, %.0f swap-outs/s, %.0f swap-ins/s; pressure %s (%d changes); disk read %.1f MB/s, written %.1f MB/s\n",
                            y.free / 1048576.0, y.file / 1048576.0, y.wired / 1048576.0, y.compressor / 1048576.0, y.compressed / 1048576.0,
                            (double)(y.compressions - lsys.compressions) / dt, (double)(y.decompressions - lsys.decompressions) / dt,
                            (double)(y.swapouts - lsys.swapouts) / dt, (double)(y.swapins - lsys.swapins) / dt, pressure_name(__atomic_load_n(&pressure_level, __ATOMIC_RELAXED)),
                            __atomic_load_n(&pressure_changes, __ATOMIC_RELAXED), (double)(rd - lread) / dt / 1048576.0, (double)(wr - lwritten) / dt / 1048576.0);
                lsys = y;
            }
            lread = rd, lwritten = wr;
            watch_pressure();
        }
        /* Which macOS the guest runs, so a log's guest PCs (busiest sites, cpus) can be named: once per machine, after
           its kernel has been up a while. */
        if (!m->kernel_named && now - m->stats_start > 20 * 24000000ull && cpu->vbar_el1 >> 48 == 0xffff) {
            m->kernel_named = 1;
            log_guest_kernel(cpu);
        }
        if (m->qos.on) {
            HvQos *q = &m->qos;
            static uint64_t last_t[5], last_sw;
            double t[5], all = 0;
            for (int k = 0; k < 5; k++) all += t[k] = (double)(q->ticks[k] - last_t[k]), last_t[k] = q->ticks[k];
            if (all <= 0) all = 1;
            if (q->pointer_class) fprintf(stderr, "  pointer class: %.0f%% of the time\n", 100 * t[3] / all);
            fprintf(stderr, "  efficiency cores: wanted %.0f%% of the time, fast for input %.0f%%, for load %.0f%%, for the start %.0f%%; busy CPU threads %.2f, in foreground work %.2f, busiest foreground thread %.0f%% of a CPU%s; switches %llu, thread moves %.0f/s\n",
                    100 * t[2] / all, 100 * t[0] / all, 100 * t[1] / all, 100 * t[4] / all, q->busy, q->busy_fg, q->top_pm / 10.0, q->held ? " (holding fast)" : "",
                    (unsigned long long)(q->switches - last_sw), RATE(qos_moves));
            last_sw = q->switches;
        }
        if (m->ncpus > 1) {
            fprintf(stderr, "  cpus:");
            for (int i = 0; i < m->ncpus; i++)
                if (m->cpus[i])
                    fprintf(stderr, " [%d] %s el%u pc %llx", i, m->cpus[i]->off ? "off" : "on", m->cpus[i]->el,
                            (unsigned long long)m->cpus[i]->pc);
            fprintf(stderr, "\n");
        }
        {
            static uint64_t kw_last[HV_KW_STATS];
            double kw[HV_KW_STATS];
            for (int k = 0; k < HV_KW_STATS; k++) kw[k] = (double)(hv_kw_stats[k] - kw_last[k]) / dt, kw_last[k] = hv_kw_stats[k];
            if (hv_kw_stats[HV_KW_MAPS])
                fprintf(stderr, "  kernel window (simulated): maps %.0f/s, unmaps %.0f/s; TLBIs by VA %.0f/s, ranges %.0f/s, of everything %.0f/s shared %.0f/s local (%.0f pages/s); %llu pages in it\n",
                        kw[HV_KW_MAPS], kw[HV_KW_UNMAPS], kw[HV_KW_VA_OPS], kw[HV_KW_RANGE_OPS], kw[HV_KW_ALL_OPS], kw[HV_KW_ALL_LOCAL],
                        kw[HV_KW_ALL_PAGES], (unsigned long long)hv_kw_live());
        }
        fprintf(stderr, "  whole-TLB flushes/s: TLBI all here %.0f, TLBI all shared %.0f, SCTLR %.0f, TTBR1 %.0f, TCR %.0f, MAIR %.0f, range of all %.0f, requests overflowed %.0f\n",
                RATE(flush_why[0]), RATE(flush_why[1]), RATE(flush_why[2]), RATE(flush_why[3]), RATE(flush_why[4]), RATE(flush_why[5]),
                RATE(flush_why[6]), RATE(flush_why[7]));
        fprintf(stderr, "  TLBI all here/s by time since a TTBR0 change: <2us %.0f, <20us %.0f, <200us %.0f, later %.0f; left out %.0f (%.0f of them late); at",
                RATE(flush_after_switch[0]), RATE(flush_after_switch[1]), RATE(flush_after_switch[2]), RATE(flush_after_switch[3]), RATE(flush_skipped),
                RATE(flush_skipped_late));
        for (int i = 0; i < 8 && s->flush_pc[i].pc; i++) fprintf(stderr, " %llx x%llu", (unsigned long long)s->flush_pc[i].pc, (unsigned long long)s->flush_pc[i].n);
        fprintf(stderr, "\n");
        if (s->flush_checked)
            fprintf(stderr, "  switch-flush checks/s: %.0f, entries walked %.0f, found out of date %.0f (flushed), access flag only %.0f\n",
                    RATE(flush_checked), RATE(flush_check_entries), RATE(flush_check_bad), RATE(flush_check_af));
        fprintf(stderr, "  cache drops/s: full %.0f, ASID %.0f, user VA %.0f, kernel VA %.0f, code %.0f (whole user half %.0f, filter full %.0f, big user range %.0f)\n", RATE(reset_why[0]),
                RATE(reset_why[1]), RATE(reset_why[2]), RATE(reset_why[3]), RATE(reset_why[4]), RATE(reset_why[5]), RATE(reset_why[6]), RATE(reset_why[7]));
        const char *hash_stats = getenv("HV_STATS_HASH");
        if (!hash_stats || atoi(hash_stats)) { /* an optional full walk for chain lengths and stale blocks */
            uint64_t used = 0, stale = 0, maxlen = 0, sumsq = 0;
            uint32_t worst = 0;
            for (uint32_t h = 0; h < HV_BLOCK_HASH; h++) {
                uint64_t len = 0;
                for (HvBlock *b = m->hash[h]; b; b = b->next) {
                    len++;
                    if (b->ram->page_gen[b->pg] != b->gen) stale++;
                }
                if (len) used++;
                sumsq += len * len;
                if (len > maxlen) maxlen = len, worst = h;
            }
            fprintf(stderr, "  block hash: %llu buckets used, %llu stale blocks, max chain %llu, mean walk %.1f\n",
                    (unsigned long long)used, (unsigned long long)stale, (unsigned long long)maxlen,
                    m->nblocks ? (double)sumsq / m->nblocks : 0.0);
            int k = 0;
            for (HvBlock *b = m->hash[worst]; b && k < 6; b = b->next, k++)
                fprintf(stderr, "    worst: va %llx pa %llx flags %x gen %u/%u\n", (unsigned long long)b->va,
                        (unsigned long long)b->pa, b->flags, b->gen, b->ram->page_gen[b->pg]);
        }
        {
            double tw = RATE(words_inline) + RATE(words_ool) + RATE(words_pool) + 1e-9;
            fprintf(stderr, "  code words: inline %.0f%% out of line %.0f%% literals %.0f%%\n", 100 * RATE(words_inline) / tw,
                    100 * RATE(words_ool) / tw, 100 * RATE(words_pool) / tw);
        }
        fprintf(stderr, "  new code pages %.0f/s; waits: tlbi acks %.0f/s %.1f%%, device lock %.0f/s %.1f%%, translation lock %.0f/s %.1f%% (of one CPU)\n",
                RATE(code_protects), RATE(syncs), RATE(sync_ticks) / 240000.0, RATE(dev_waits), RATE(dev_wait_ticks) / 240000.0,
                RATE(tr_waits), RATE(tr_wait_ticks) / 240000.0);
        {
            double l = RATE(syncs) + 1e-9;
            fprintf(stderr, "  tlbi ack waits by length/s: <10us %.0f (%.1f%%), <100us %.0f (%.1f%%), <1ms %.0f (%.1f%%), longer %.0f (%.1f%%); "
                            "at 100 us the CPU waited for was: off a core %.0f, on one %.0f (mid walk %.0f, mid cache fill %.0f)\n",
                    RATE(sync_len[0]), RATE(sync_len_ticks[0]) / 240000.0, RATE(sync_len[1]), RATE(sync_len_ticks[1]) / 240000.0,
                    RATE(sync_len[2]), RATE(sync_len_ticks[2]) / 240000.0, RATE(sync_len[3]), RATE(sync_len_ticks[3]) / 240000.0,
                    RATE(sync_probe[0]), RATE(sync_probe[1]), RATE(sync_probe[2]), RATE(sync_probe[3]));
            fprintf(stderr, "  at 1 ms the CPU waited for was/s: running %.1f, translating %.1f, in a helper %.1f, waiting for acks %.1f, at the flush barrier %.1f, off a core %.1f\n",
                    RATE(sync_phase[0]), RATE(sync_phase[1]), RATE(sync_phase[2]), RATE(sync_phase[3]), RATE(sync_phase[4]), RATE(sync_phase[5]));
            (void)l;
        }
        fprintf(stderr, "  light lookups failed/s: odd %.0f, filters full %.0f, no mapping %.0f, no block yet %.0f; walked %.0fK/s\n",
                RATE(light_fail[0]), RATE(light_fail[1]), RATE(light_fail[2]), RATE(light_fail[3]), RATE(light_walks) / 1e3);
        fprintf(stderr, "  big user-range TLBIs/s: %.0f TLB only in the range, %.0f with no cached targets to drop; big kernel ranges %.0f\n",
                RATE(tlb_range_flushes), RATE(range_spared), RATE(kernel_ranges));
        fprintf(stderr, "  whole branch-cache drops/s: user half %.0f, kernel half %.0f, a process's by TLBI ASID %.0f, by a range of 64 MB+ %.0f\n",
                RATE(ijc_reset_kind[0]), RATE(ijc_reset_kind[1]), RATE(ijc_reset_kind[2]), RATE(ijc_reset_kind[3]));
        fprintf(stderr, "  code changes/s: no cached target into the page %.0f, that VA page's targets dropped %.0f, all dropped %.0f\n",
                RATE(code_ijc[0]), RATE(code_ijc[1]), RATE(code_ijc[2]));
        fprintf(stderr, "  TLBIs left to other CPUs/s: raced %.0f, every address space's cached targets %.0f, big range %.0f, ASID or all %.0f\n",
                RATE(posted_kind[0]), RATE(posted_kind[3]), RATE(posted_kind[1]), RATE(posted_kind[2]));
        fprintf(stderr, "  remote drop races/s: walking %.0f, filling %.0f, during %.0f; walks of other pages let through %.0f\n", RATE(race_kind[0]), RATE(race_kind[1]), RATE(race_kind[2]),
                RATE(race_other_page));
        {
            static const char *kn[16] = {"copy", "pcrel", "branch", "branch-reg", "eret", "literal", "memory", "prefetch",
                                         "exception", "sysreg", "sys", "barrier", "wait", "pac", "undef", "?"};
            uint64_t ti = 0, tw = 0;
            for (int k = 0; k < 16; k++) ti += s->kind_insns[k] - last->kind_insns[k], tw += s->kind_words[k] - last->kind_words[k];
            if (ti) {
                fprintf(stderr, "  inline words per insn %.2f:", (double)tw / ti);
                for (int k = 0; k < 16; k++) {
                    uint64_t i = s->kind_insns[k] - last->kind_insns[k], w = s->kind_words[k] - last->kind_words[k];
                    if (i * 200 >= ti) fprintf(stderr, " %s %.0f%%x%.1f", kn[k], 100.0 * i / ti, (double)w / i);
                }
                fprintf(stderr, "\n");
            }
        }
        fprintf(stderr, "  user light fills: shared region %.0fK/s, elsewhere %.0fK/s\n", RATE(light_region[0]) / 1e3, RATE(light_region[1]) / 1e3);
        fprintf(stderr, "  code-page protects/s: none %.0f, one entry %.0f, whole-TLB scans %.0f\n", RATE(protect_kind[0]),
                RATE(protect_kind[1]), RATE(protect_kind[2]));
        fprintf(stderr, "  fast resume refused/s: state %.0f, exit request %.0f, interrupt %.0f, timer %.0f, not cached %.0f\n", RATE(fr_fail[0]),
                RATE(fr_fail[1]), RATE(fr_fail[2]), RATE(fr_fail[3]), RATE(fr_fail[4]));
        fprintf(stderr, "  WFE waits in place %.0f/s (nothing monitored %.0f/s, ISR_EL1 polls %.0f/s); exits chained as placed %.0f/s; SVC/ERET resumed in place %.0f/s\n",
                RATE(wfe_waits), RATE(wfe_idle), RATE(isr_waits), RATE(chained_early), RATE(fast_resumes));
        fprintf(stderr, "  exit requests/s: TLBI posts %.0f, wakes %.0f (of them device work %.0f), kick all %.0f, own %.0f\n",
                RATE(kick_src[0]), RATE(kick_src[1]), RATE(kick_src[3]), RATE(kick_src[2]), RATE(kick_src[4]));
        fprintf(stderr, "  light refills %.0fK/s, light branch-cache fills %.0fK/s, chained to other pages %.0f/s\n", RATE(refills) / 1e3,
                RATE(ijc_light) / 1e3, RATE(xchained));
        fprintf(stderr, "  process switches: %.0f/s saved, %.0f/s restored, %.0f/s dropped by a TLBI (%.0f entries each)\n", RATE(stash_saves), RATE(stash_hits), RATE(stash_stale),
                s->stash_hits - last->stash_hits ? (double)(s->stash_entries - last->stash_entries) / (s->stash_hits - last->stash_hits) : 0.0);
        fprintf(stderr, "  tlb misses K/s: el0 empty %.0f el0 conflict %.0f el1 empty %.0f el1 conflict %.0f\n",
                RATE(tlb_miss_kind[0]) / 1e3, RATE(tlb_miss_kind[1]) / 1e3, RATE(tlb_miss_kind[2]) / 1e3, RATE(tlb_miss_kind[3]) / 1e3);
        fprintf(stderr, "  slow mem causes K/s: mmio %.0f code-page write %.0f page end %.0f tlb miss %.0f other %.0f entry-but-tag %.0f\n",
                RATE(slow_why[0]) / 1e3, RATE(slow_why[1]) / 1e3, RATE(slow_why[2]) / 1e3, RATE(slow_why[3]) / 1e3,
                RATE(slow_why[4]) / 1e3, RATE(slow_why[5]) / 1e3);
        fprintf(stderr, "  slow mem on pages mapped under 16 KB: %.0fK/s; at (MB, el)", RATE(small_pages) / 1e3);
        for (int i = 0; i < 8 && s->small_at[i].mb; i++)
            fprintf(stderr, " %llx/%d x%llu", (unsigned long long)(s->small_at[i].mb >> 1), (int)(s->small_at[i].mb & 1), (unsigned long long)s->small_at[i].n);
        fprintf(stderr, "\n");
        fprintf(stderr, "  slow mem K/s: single %.0f pair %.0f literal %.0f ldra %.0f ordered %.0f excl %.0f cas %.0f casp %.0f atomic %.0f vec %.0f/%.0f\n",
                RATE(slow_kind[0]) / 1e3, RATE(slow_kind[1]) / 1e3, RATE(slow_kind[2]) / 1e3, RATE(slow_kind[3]) / 1e3,
                RATE(slow_kind[4]) / 1e3, RATE(slow_kind[5]) / 1e3, RATE(slow_kind[6]) / 1e3, RATE(slow_kind[7]) / 1e3,
                RATE(slow_kind[8]) / 1e3, RATE(slow_kind[9]) / 1e3, RATE(slow_kind[10]) / 1e3);
        fprintf(stderr, "  ijc fills into: empty %.0fK/s, live other salt %.0fK/s, dead salt %.0fK/s, same salt %.0fK/s\n",
                RATE(fill_kind[0]) / 1e3, RATE(fill_kind[1]) / 1e3, RATE(fill_kind[3]) / 1e3, RATE(fill_kind[2]) / 1e3);
        fprintf(stderr, "  light fills into: empty %.0fK/s, live other salt %.0fK/s, dead salt %.0fK/s, same salt %.0fK/s\n",
                RATE(light_kind[0]) / 1e3, RATE(light_kind[1]) / 1e3, RATE(light_kind[3]) / 1e3, RATE(light_kind[2]) / 1e3);
        fprintf(stderr, "  misses at: RET %.0fK/s, BR/BLR %.0fK/s, B/BL %.0fK/s, conditional %.0fK/s, MSR %.0fK/s, other %.0fK/s, unknown %.0fK/s\n",
                RATE(miss_kind[0]) / 1e3, RATE(miss_kind[1]) / 1e3, RATE(miss_kind[2]) / 1e3, RATE(miss_kind[3]) / 1e3,
                RATE(miss_kind[4]) / 1e3, RATE(miss_kind[5]) / 1e3, RATE(miss_kind[6]) / 1e3);
        fprintf(stderr, "  entries %.2fM/s: chain fill %.0f%%, kick %.0f%%, exception/sysreg %.0f%%, interrupt %.0f%%, cached target %.0f%%, cache miss %.0f%%\n",
                tot / 1e6, 100 * RATE(why[0]) / tot, 100 * RATE(why[1]) / tot, 100 * RATE(why[2]) / tot,
                100 * RATE(why[3]) / tot, 100 * RATE(why[4]) / tot, 100 * RATE(why[5]) / tot);
    }
#undef RATE
    if (m->prof) print_profile(m);
    /* The busiest system registers or SYS operations (reads + writes) this interval, from every CPU's table. */
    static uint64_t reg_hist[65536];
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        uint64_t *h = __atomic_load_n(&m->percpu[i].reg_hist, __ATOMIC_ACQUIRE);
        for (uint32_t r = 0; h && r < 65536; r++)
            if (__atomic_load_n(&h[r], __ATOMIC_RELAXED)) reg_hist[r] += __atomic_exchange_n(&h[r], 0, __ATOMIC_RELAXED);
    }
    for (int k = 0; k < 14; k++) {
        uint64_t best = 0;
        uint32_t bi = 0;
        for (uint32_t r = 0; r < 65536; r++) {
            uint64_t n = (reg_hist[r] & 0xffffffff) + (reg_hist[r] >> 32);
            if (n > best) best = n, bi = r;
        }
        if (!best) break;
        fprintf(stderr, "   S%u_%u_C%u_C%u_%u: %.0f reads %.0f writes/sys per s\n", bi >> 14, (bi >> 11) & 7, (bi >> 7) & 15,
                (bi >> 3) & 15, bi & 7, (double)(reg_hist[bi] & 0xffffffff) / dt, (double)(reg_hist[bi] >> 32) / dt);
        reg_hist[bi] = 0;
    }
    memset(reg_hist, 0, sizeof reg_hist);
    /* Where the busiest of them are in the guest: the same instruction on every CPU counts once. */
    static HvRegSite sites[HV_MAX_CPUS * HV_REG_SITES];
    int nsites = 0;
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        const HvRegSite *t = __atomic_load_n(&m->percpu[i].reg_sites, __ATOMIC_ACQUIRE);
        for (int k = 0; t && k < HV_REG_SITES; k++) {
            uint64_t at = __atomic_load_n(&t[k].pc, __ATOMIC_ACQUIRE);
            if (!at) continue;
            uint32_t n = __atomic_load_n(&t[k].n, __ATOMIC_RELAXED);
            int j = 0;
            while (j < nsites && sites[j].pc != at) j++;
            if (j == nsites) sites[nsites++] = (HvRegSite){at, t[k].reg, 0};
            sites[j].n += n;
        }
    }
    __atomic_fetch_add(&m->reg_site_gen, 1, __ATOMIC_RELAXED);
    for (int k = 0; k < 8 && nsites; k++) {
        int bi = 0;
        for (int j = 1; j < nsites; j++)
            if (sites[j].n > sites[bi].n) bi = j;
        if (!sites[bi].n) break;
        uint32_t r = sites[bi].reg & 0xffff;
        const char *how = sites[bi].reg >> 17 ? "op" : sites[bi].reg >> 16 ? "write" : "read";
        fprintf(stderr, "%s S%u_%u_C%u_C%u_%u %s at %llx %.0f/s", k ? "," : "   busiest sites:", r >> 14, (r >> 11) & 7,
                (r >> 7) & 15, (r >> 3) & 15, r & 7, how, (unsigned long long)sites[bi].pc, (double)sites[bi].n / dt);
        sites[bi].n = 0;
    }
    if (nsites) fputc('\n', stderr);
    {
        /* Which guest processes the CPUs ran (hv_proc_sample), by name, all CPUs together. */
        static HvProcSample all[HV_MAX_CPUS * HV_PROC_SLOTS];
        int nall = 0;
        uint64_t total = 0;
        for (int i = 0; i < HV_MAX_CPUS; i++) {
            const HvProcSample *t = __atomic_load_n(&m->percpu[i].procs, __ATOMIC_ACQUIRE);
            for (int k = 0; t && k < HV_PROC_SLOTS; k++) {
                uint32_t n = __atomic_load_n(&t[k].n, __ATOMIC_ACQUIRE);
                if (!n) continue;
                int j = 0;
                while (j < nall && strncmp(all[j].name, t[k].name, sizeof all[j].name)) j++;
                if (j == nall) {
                    memcpy(all[nall].name, t[k].name, sizeof all[nall].name);
                    all[nall].name[sizeof all[nall].name - 1] = 0;
                    all[nall].n = all[nall].el1 = all[nall].low = 0;
                    nall++;
                }
                all[j].n += n, all[j].el1 += t[k].el1, all[j].low += t[k].low;
                total += n;
            }
        }
        __atomic_fetch_add(&m->proc_gen, 1, __ATOMIC_RELAXED);
        if (total) {
            fprintf(stderr, "   guest processes running (%.0f samples/s, about 4 CPU-ms each):", (double)total / dt);
            for (int k = 0; k < 10; k++) {
                int bi = -1;
                for (int j = 0; j < nall; j++)
                    if (all[j].n && (bi < 0 || all[j].n > all[bi].n)) bi = j;
                if (bi < 0) break;
                fprintf(stderr, "%s %s %.0f%% (kernel %.0f%%", k ? "," : "", all[bi].name, 100.0 * all[bi].n / (double)total,
                        100.0 * all[bi].el1 / (double)all[bi].n);
                if (all[bi].low) fprintf(stderr, ", utility QoS or lower %.0f%%", 100.0 * all[bi].low / (double)all[bi].n);
                fputc(')', stderr);
                all[bi].n = 0;
            }
            fputc('\n', stderr);
        }
        /* The same samples by the guest thread's QoS (hv_guest_qos). */
        static uint64_t shown[8];
        uint64_t d[8], qn = 0;
        for (int k = 0; k < 8; k++) {
            uint64_t c = __atomic_load_n(&m->qos.qos_n[k], __ATOMIC_RELAXED);
            qn += d[k] = c - shown[k];
            shown[k] = c;
        }
        if (qn) {
            static const char *names[8] = {"not read", "maintenance", "background", "utility", "default", "user initiated", "user interactive", "7"};
            fprintf(stderr, "   guest threads running by QoS:");
            for (int k = 6, first = 1; k >= 0; k--)
                if (d[k]) fprintf(stderr, "%s %s %.0f%%", first ? "" : ",", names[k], 100.0 * d[k] / (double)qn), first = 0;
            if (d[7]) fprintf(stderr, ", 7 %.0f%%", 100.0 * d[7] / (double)qn);
            fputc('\n', stderr);
        }
    }
    print_spike(m);
    *last = *s;
    m->stats_last = now;
    hv_fp_enter(cpu);
}

/* Fill the slot of the chainable exit a block just left through, so it jumps
   straight to b next time. Chains never need undoing: both blocks are in the
   same 16 KB page, so when that page's code is invalidated the stale blocks are
   only reachable from each other, and the exit_req check before every chained
   jump gets a block that just wrote its own page back to the dispatcher. */
static void chain(HvMachine *m, uint64_t *slot, HvBlock *b) {
    uint32_t idx = (uint32_t)(slot - m->slots);
    uint32_t *site = hv_slot_dec(m, m->slot_site[idx]);
    if (m->gen_checks && (b->jit_gen != m->jit_gen || (site && (uint64_t)(site - m->jit.base) >= hv_jit_extent(&m->jit))))
        fprintf(stderr, "hengevm: chain slot %u site %p to rx+%llx va %llx: block gen %u now %u\n", idx, (void *)site, (unsigned long long)(b->code - m->jit.base) * 4, (unsigned long long)b->va, b->jit_gen, m->jit_gen);
    uint64_t xa = m->slot_xa[idx];
    uint64_t page_pa = b->pa & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    if (xa) {
        /* From another page: only to the block in the physical page the exit's
           check names, and not a stale one (see hv_invalidate_code). */
        uint64_t host = (uint64_t)(uintptr_t)(b->ram->host + (page_pa - b->ram->pa));
        if (host - (b->va & ~((1ull << HV_TLB_PAGE_BITS) - 1)) != xa) return;
    }
    tr_lock(m);
    if (__atomic_load_n(&b->ram->page_gen[b->pg], __ATOMIC_ACQUIRE) != b->gen || m->slot_tseg[idx] || m->slots[idx] || (xa && m->slot_xpa[idx])) {
        pthread_mutex_unlock(&m->tr_mu);
        return;
    }
    uint32_t tseg = hv_jit_seg_of(m, b->code);
    int patched = 0;
    if (xa) {
        m->slot_xpa[idx] = page_pa | 1;
        hv_slot_xlist_insert(m, b->ram, b->pg, idx); /* on the target page's list (hv_invalidate_code) */
    }
    __atomic_store_n(slot, (uint64_t)(uintptr_t)b->code, __ATOMIC_RELEASE);
    /* And the stub's B, when the target is in its range: a direct branch, no load. */
    site = hv_slot_dec(m, m->slot_site[idx]);
    int64_t off = site ? b->code - site : 0;
    if (site && off >= -(1 << 25) && off < (1 << 25)) {
        uint32_t insn = 0x14000000u | (uint32_t)(off & 0x3ffffff);
        hv_jit_write(&m->jit, site, &insn, 4);
        patched = 1;
        hv_jit_finish_branch(&m->jit, site); /* B to B; the stub follows the slot meanwhile */
    }
    uint32_t *cond = hv_slot_dec(m, m->slot_cond[idx]);
    if (!xa && cond) { /* the conditional branch to that stub, too */
        uint32_t insn = hv_jit_read(&m->jit, cond);
        if (hv_branch_retarget(&insn, b->code - cond)) {
            hv_jit_write(&m->jit, cond, &insn, 4);
            hv_jit_finish(&m->jit, cond, 1);
            patched = 1;
        }
    }
    hv_slot_target_insert(m, tseg, idx, patched);
    m->stats.chained++;
    if (xa && m->stats_interval) m->stats.xchained++;
    pthread_mutex_unlock(&m->tr_mu);
}

static int run_loop(HvCpu *cpu, int one);

static int run(HvCpu *cpu, int one) {
    int r = run_loop(cpu, one);
    park(cpu);
    hv_self = NULL;
    return r;
}

/* A powered-off CPU waits here, without the big lock, for PSCI CPU_ON. */
static void wait_while_off(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    hv_big_unlock(m);
    park(cpu);
    pthread_mutex_lock(&p->wake_mu);
    __atomic_store_n(&cpu->parked_off, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&p->sleeping, HV_SLEEP_CONDVAR, __ATOMIC_SEQ_CST); /* a halt wakes it through hv_cpu_wake */
    while (__atomic_load_n(&cpu->off, __ATOMIC_ACQUIRE) && !cpu->halted) {
        __atomic_store_n(&p->wake_pending, 0, __ATOMIC_SEQ_CST);
        pthread_cond_wait(&p->wake_cv, &p->wake_mu);
    }
    __atomic_store_n(&p->sleeping, HV_SLEEP_NONE, __ATOMIC_SEQ_CST);
    __atomic_store_n(&cpu->parked_off, 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&p->wake_mu);
    unpark(cpu);
    hv_big_lock(m);
}

/* Dropping every translation: the CPU that finds a flush pending waits until
   all the others have parked (at this barrier, asleep or off), flushes, and
   lets them go. Nobody holds a lock while waiting here. */
static void stop_the_world(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    pthread_mutex_lock(&m->stw_mu);
    if (__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST) && !m->stw_active) {
        __atomic_store_n(&m->stw_active, 1, __ATOMIC_SEQ_CST);
        int kind = __atomic_exchange_n(&m->flush_pending, 0, __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&m->stw_mu);
        hv_machine_kick_all(m);
        if (cpu->pc_state) __atomic_store_n(&cpu->pc_state->phase, HV_PHASE_FLUSH, __ATOMIC_RELAXED);
        for (uint32_t spins = 0;; spins++) {
            int busy = 0;
            for (int i = 0; i < m->ncpus; i++)
                if (m->cpus[i] && m->cpus[i] != cpu && __atomic_load_n(&m->cpus[i]->pc_state->active, __ATOMIC_SEQ_CST)) busy = 1;
            if (!busy) break;
            hv_cpu_process_requests(cpu); /* one of them may be waiting on a TLBI of ours */
            if (spins > 100) sched_yield();
        }
        if (m->gen_checks) for (int i = 0; i < m->ncpus; i++) if (m->cpus[i] && m->cpus[i] != cpu && m->cpus[i]->pc_state->active) fprintf(stderr, "hengevm: flush while cpu %d is active\n", i);
        uint64_t jump = __atomic_exchange_n(&m->counter_jump, 0, __ATOMIC_SEQ_CST);
        if (jump) {
            m->cntvoff -= jump;
            for (int i = 0; i < m->ncpus; i++) if (m->cpus[i]) m->cpus[i]->cntvoff = m->cntvoff;
        }
        if (kind != HV_FLUSH_STOP) {
            pthread_mutex_lock(&m->tr_mu);
            if (kind == HV_FLUSH_EVICT) hv_evict_blocks(m);
            else hv_flush_blocks(m);
            pthread_mutex_unlock(&m->tr_mu);
        }
        if (cpu->pc_state) __atomic_store_n(&cpu->pc_state->phase, HV_PHASE_RUN, __ATOMIC_RELAXED);
        pthread_mutex_lock(&m->stw_mu);
        __atomic_store_n(&m->stw_active, 0, __ATOMIC_SEQ_CST);
        pthread_cond_broadcast(&m->stw_cv);
        pthread_mutex_unlock(&m->stw_mu);
        if (jump) for (int i = 0; i < m->ncpus; i++) if (m->cpus[i]) hv_cpu_wake(m->cpus[i]); /* look at the timers again */
    } else if (m->stw_active) {
        park(cpu);
        while (m->stw_active) pthread_cond_wait(&m->stw_cv, &m->stw_mu);
        pthread_mutex_unlock(&m->stw_mu);
        unpark(cpu);
    } else {
        pthread_mutex_unlock(&m->stw_mu);
    }
}

int hv_run(HvCpu *cpu) {
    if (cpu->pc_state) {
        cpu->pc_state->thread = mach_thread_self();
        cpu->pc_state->qos_have = HV_QOS_FAST; /* a new thread (a resume makes them anew) starts with the base class */
    }
    hv_big_lock(cpu->m);
    hv_fp_enter(cpu);
    int r = run(cpu, 0);
    hv_fp_leave(cpu);
    hv_big_unlock(cpu->m);
    return r;
}

int hv_run_one(HvCpu *cpu) {
    hv_big_lock(cpu->m);
    hv_fp_enter(cpu);
    int r = run(cpu, 1);
    hv_fp_leave(cpu);
    hv_big_unlock(cpu->m);
    return r;
}

/* Bring-up aid (log >= 4): report the first block entered with a host address
   in a guest register, which means the translator leaked one. */
static int host_pointer_check(HvCpu *cpu, uint64_t prev_pc) {
    HvMachine *m = cpu->m;
    for (int r = 0; r < 31; r++) {
        uint64_t v = cpu->x[r];
        const char *what = NULL;
        for (int i = 0; i < m->nram && !what; i++)
            if (v - (uint64_t)(uintptr_t)m->ram[i].host < m->ram[i].size && m->ram[i].pa != (uint64_t)(uintptr_t)m->ram[i].host)
                what = "host copy of guest RAM";
        if (v - (uint64_t)(uintptr_t)m->jit.base < m->jit.capacity * 4) what = "JIT region";
        if (v - (uint64_t)(uintptr_t)cpu < sizeof *cpu) what = "HvCpu";
        if (what) {
            fprintf(stderr, "host pointer: x%d = %llx (%s) entering %llx, previous block %llx\n", r,
                    (unsigned long long)v, what, (unsigned long long)cpu->pc, (unsigned long long)prev_pc);
            return 1;
        }
    }
    return 0;
}

static int run_loop(HvCpu *cpu, int one) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = &m->percpu[cpu->index];
    uint32_t since_tick = 0;
    uint64_t next_due = 0; /* host time of this CPU's next timer event, from its last tick (0: none armed) */
    uint64_t last_fault = ~0ull, prev_pc = 0;
    HvBlock *prev_b = NULL;
    uint64_t *pending_chain = NULL;
    uint64_t chain_pc = 0;    /* where that exit was going, and in which state */
    uint32_t chain_flags = 0;
    uint32_t last_reason = HV_EXIT_BRANCH;
    hv_self = cpu;
    unpark(cpu);
    for (;;) {
        if (__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST) || __atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST)) {
            stop_the_world(cpu);
            pending_chain = NULL;
            prev_b = NULL;
            continue;
        }
        hv_cpu_process_requests(cpu);
        if (cpu->halted) return HV_EXIT_HALT;
        if (cpu->off) {
            wait_while_off(cpu); /* comes back after CPU_ON, reset to its entry point */
            pending_chain = NULL;
            last_reason = HV_EXIT_EXCEPTION;
            continue;
        }
        /* Someone asked the CPU to leave (the 1 ms kicker, a device, an invalidation): service devices now. */
        int kicked = __atomic_exchange_n(&cpu->exit_req, 0, __ATOMIC_RELAXED) != 0;
        if (kicked && m->big_lock_on) {
            /* Give another CPU its turn. Whatever it does in between may touch
               what this CPU's exclusive monitor watches, so the monitor clears. */
            cpu->excl_addr = ~0ull;
            hv_big_yield(m);
        }
        /* Ticks take the device lock, so not every few blocks: on a kick (the 1 ms
           kicker, a device with work for CPU 0, an interrupt raised for this
           CPU) or once this CPU's own timer is due. */
        if (m->tick && (kicked || (++since_tick >= 64 && (since_tick = 0, (next_due = cpu->timer_due) && mach_absolute_time() >= next_due)))) {
            since_tick = 0;
            next_due = m->tick(m, cpu);
            cpu->timer_due = next_due;
            hv_qos_check(cpu); /* a busy CPU never sleeps: look here too */
        }
        int why = pending_chain ? 0 : kicked ? 1 : last_reason != HV_EXIT_BRANCH ? 2 : 5;
        if (hv_check_interrupts(cpu)) {
            pending_chain = NULL;
            why = 3;
        }
        if (cpu->pc == m->stop_pc || cpu->pc == m->stop_pc2) {
            if (!m->stop_hook) return HV_EXIT_HALT;
            m->stop_hook(cpu);
            pending_chain = NULL; /* every call must come back through here */
        }

        if ((m->log || m->gen_checks) && cpu->el && (cpu->sctlr_el1 & 1) && !((cpu->pc >> 55) & 1) && cpu->pc >= 0x100000000ull) { /* EL1 at a user address: how did we get here? */
            static int reported;
            if (reported++ < 4) {
                fprintf(stderr, "hengevm: el1 at user pc %llx: previous block %llx flags %x (%u insns), exit reason %u, why %d, "
                                "miss site %llx, elr %llx spsr %llx x30 %llx, fast resumes %llu\n  recent:",
                        (unsigned long long)cpu->pc, (unsigned long long)prev_pc, prev_b ? prev_b->flags : 0, prev_b ? prev_b->ninsns : 0,
                        last_reason, why, (unsigned long long)cpu->miss_site, (unsigned long long)cpu->elr_el1,
                        (unsigned long long)cpu->spsr_el1, (unsigned long long)cpu->x[30], (unsigned long long)m->stats.fast_resumes);
                for (int k = 0; k < 16; k++)
                    fprintf(stderr, " %llx", (unsigned long long)p->recent[(p->nrecent + k) & 15]);
                fprintf(stderr, "\n");
            }
        }
        if (m->log && !cpu->el && ((cpu->pc >> 55) & 1)) { /* EL0 can never run kernel code: say how we got here */
            static int reported;
            if (reported++ < 4)
                fprintf(stderr, "hengevm: el0 at kernel pc %llx: previous block %llx, exit reason %u, why %d, miss site %llx, "
                                "elr %llx spsr %llx x30 %llx\n",
                        (unsigned long long)cpu->pc, (unsigned long long)prev_pc, last_reason, why,
                        (unsigned long long)cpu->miss_site, (unsigned long long)cpu->elr_el1,
                        (unsigned long long)cpu->spsr_el1, (unsigned long long)cpu->x[30]);
        }
        uint64_t pa;
        uint32_t avail;
        const uint32_t *code = hv_mmu_fetch(cpu, cpu->pc, &pa, &avail);
        if (!code) { /* the instruction abort was taken */
            /* The pc is the vector now, not the branch target: the exit that got
               here must not be chained to whatever runs next (that put EL0 code
               on a path straight into the kernel's vector code). */
            pending_chain = NULL;
            if (cpu->pc == last_fault) return HV_EXIT_FAULT_LOOP;
            last_fault = cpu->pc;
            continue;
        }
        last_fault = ~0ull;
        uint64_t flushes = m->stats.block_flushes + m->stats.evictions;
        HvBlock *b = lookup(cpu, cpu->pc, pa, block_flags(cpu), code, avail);
        /* A flush or eviction while translating may have freed the slot the last exit came
           through, and new blocks may have it now: chaining it would rewrite one of theirs. */
        if (m->stats.block_flushes + m->stats.evictions != flushes) pending_chain = NULL;
        if (!b) {
            /* Everything is about to be dropped, or just was (another CPU may have
               done the flush this lookup asked for): try again after. */
            if (m->flush_pending || __atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST) || m->stats.block_flushes + m->stats.evictions != flushes) continue;
            fprintf(stderr, "hengevm: cannot translate block at %llx\n", (unsigned long long)cpu->pc);
            park(cpu);
            return HV_EXIT_UNSUPPORTED;
        }
        /* Remember it for indirect branches (not the tests' stop PC: that must reach us). */
        /* EL0 tables only hold user VAs and EL1 tables kernel VAs, so each half has its own salt. */
        int kernel = b->flags & HV_BLOCK_EL1;
        if (m->chain && b->va != m->stop_pc && b->va != m->stop_pc2 && (int)((b->va >> 55) & 1) == kernel) {
            HvPerCpu *pcs = cpu->pc_state;
            uint64_t *t = pcs->ijc + (size_t)(b->flags & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8);
            uint64_t tag = b->va ^ cpu->ijc_salt[kernel];
            uint64_t *ent = t + (size_t)hv_ijc_index(tag) * 2;
            if (why == 5 && (ent[0] == tag || ent[2] == tag)) {
                why = 4; /* it was cached: not a miss */
                static int dbg = -1, shown;
                if (dbg < 0) dbg = getenv("HV_IJC_DEBUG") != NULL;
                if (dbg) { /* what instruction came just before the target (put_exit leaves with pc + 4) */
                    static uint64_t hist[4], total;
                    uint32_t before = 0;
                    uint64_t off = b->pa - b->ram->pa;
                    if (off & 0x3fff) memcpy(&before, b->ram->host + off - 4, 4);
                    int k = cpu->miss_site ? 0 : before == 0xd5033fdf ? 1 : (before & 0xfff00000u) == 0xd5100000u ? 2 : 3;
                    hist[k]++;
                    if (++total % 200000 == 0)
                        fprintf(stderr, "ijc cached-miss kinds: ijc site %llu, after ISB %llu, after MSR %llu, other %llu\n",
                                (unsigned long long)hist[0], (unsigned long long)hist[1], (unsigned long long)hist[2],
                                (unsigned long long)hist[3]);
                    static uint64_t msrs;
                    if (k == 2 && ++msrs % 20000 == 0)
                        fprintf(stderr, "ijc cached-miss msr: S%u_%u_C%u_C%u_%u\n", 2 + ((before >> 19) & 1), (before >> 16) & 7,
                                (before >> 12) & 15, (before >> 8) & 15, (before >> 5) & 7);
                    static uint64_t others;
                    if (k == 3 && ++others % 50000 == 0 && shown < 60) {
                        shown++;
                        fprintf(stderr, "ijc cached-miss other: target %llx el%u reason %u, insn before %08x\n", (unsigned long long)b->va, cpu->el, last_reason, before);
                    }
                }
                if (0) {
                    shown++;
                    uint32_t last = 0;
                    if (prev_b && prev_b->ninsns)
                        memcpy(&last, prev_b->ram->host + (prev_b->pa - prev_b->ram->pa) + 4 * (prev_b->ninsns - 1), 4);
                    fprintf(stderr, "ijc cached-miss: target %llx flags %x from site %llx (prev block %llx flags %x, %u insns, last %08x, reason %u)\n",
                            (unsigned long long)b->va, b->flags, (unsigned long long)cpu->miss_site,
                            (unsigned long long)prev_pc, prev_b ? prev_b->flags : 0, prev_b ? prev_b->ninsns : 0, last, last_reason);
                }
            }
            if (m->stats_interval) { /* what the fill replaces: nothing (cold), another salt's entry, or another target */
                uint64_t old = ent[0];
                int kind = !old ? 0 : (old >> 48) != (tag >> 48) ? 1 : 2;
                if (kind == 1) { /* another salt: is it still in use, or dead (dropped address space, reset)? */
                    uint32_t c = (uint32_t)(old >> 48);
                    int alive = kernel ? (c ^ 0xffff) == cpu->kernel_gen : cpu->asid_cid[cpu->cid_asid[c]] == c;
                    if (!alive) kind = 3;
                }
                hv_cpu_stats(cpu)->fill_kind[kind]++;
            }
            if (hv_ijc_fill_checked(cpu, b) && m->stats_interval) hv_cpu_stats(cpu)->ijc_fills++;
        }
        /* The block before left through a chainable direct branch to this one: link them. */
        /* Only if nothing in between (an abort, an interrupt) sent the CPU elsewhere. */
        if (pending_chain && !m->trace && b->va == chain_pc && b->flags == chain_flags) chain(m, pending_chain, b);
        pending_chain = NULL;
        if (m->trace) fprintf(stderr, "block %llx el%u\n", (unsigned long long)cpu->pc, cpu->el);
        if (m->log >= 4 && host_pointer_check(cpu, prev_pc)) return HV_EXIT_UNSUPPORTED;
        prev_pc = cpu->pc;
        prev_b = b;
        if (m->stats_interval) hv_cpu_stats(cpu)->why[why]++;
        p->recent[p->nrecent++ & 15] = cpu->pc | cpu->el;
        if (why == 5 && m->stats_interval) {
            int kind = 6;
            /* A plain walk: fetching could raise an abort in the guest. */
            HvWalk w;
            uint32_t i = 0;
            if (cpu->miss_site) hv_mmu_walk(cpu, cpu->miss_site, HV_ACC_EXEC, cpu->el, &w);
            if (cpu->miss_site && !w.fsc && hv_phys_read(m, w.pa, &i, 4) == 0) {
                if ((i & 0xfffffc1fu) == 0xd65f0000u || (i & 0xfffffbffu) == 0xd65f0bffu) kind = 0;         /* RET, RETAA/AB */
                else if ((i & 0xfe9f0000u) == 0xd61f0000u) kind = 1; /* BR, BLR and their PAC forms (bit 24) */
                else if ((i & 0x7c000000u) == 0x14000000u) kind = 2;                                         /* B, BL */
                else if ((i & 0xff000010u) == 0x54000000u || (i & 0x7e000000u) == 0x34000000u ||
                         (i & 0x7e000000u) == 0x36000000u) kind = 3;                                        /* B.cond, CB(N)Z, TB(N)Z */
                else if ((i & 0xfff8f01fu) == 0xd500401fu) kind = 4;                                         /* MSR (immediate) */
                else kind = 5;
            }
            hv_cpu_stats(cpu)->miss_kind[kind]++;
        }
        cpu->miss_site = 0; /* only the next lookup miss sets it again */
        cpu->exit_reason = HV_EXIT_BRANCH;
        cpu->last_stub = 0;
        cpu->icount++;
        uint64_t entered = ++hv_cpu_stats(cpu)->blocks;
        if (m->stats_interval && cpu->index == 0 && (entered & 0xffff) == 0) print_stats(cpu);
        if (m->gen_checks && ((uint64_t)(b->code - m->jit.base) >= hv_jit_extent(&m->jit) || b->jit_gen != __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST)))
            fprintf(stderr, "hengevm: cpu %u entering %p (rx+%llx, used %llx) for va %llx: block gen %u, now %u, maker %u\n", cpu->index, (void *)b->code, (unsigned long long)(b->code - m->jit.base) * 4, (unsigned long long)m->jit.used * 4, (unsigned long long)b->va, b->jit_gen, m->jit_gen, b->maker);
        hv_enter(cpu, b->code);

        if (cpu->exit_reason == HV_EXIT_BRANCH && cpu->last_stub && m->chain) {
            pending_chain = (uint64_t *)cpu->last_stub;
            chain_pc = cpu->pc;
            chain_flags = block_flags(cpu); /* the exiting block's state (a block ends where its state changes) */
        }
        last_reason = cpu->exit_reason;
        switch (cpu->exit_reason) {
        case HV_EXIT_BRANCH:
        case HV_EXIT_EXCEPTION:
        case HV_EXIT_SYSREG:
        case HV_EXIT_FLUSH:
            break;
        case HV_EXIT_WFI:
            if (wait_for_interrupt(cpu) != 0) return HV_EXIT_WFI;
            break;
        default:
            return (int)cpu->exit_reason;
        }
        if (one) return HV_EXIT_BRANCH;
    }
}
