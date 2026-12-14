#include "native_calls.h"

#include <CommonCrypto/CommonDigest.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "dispatch.h"
#include "mmu.h"

/* uncompress in /usr/lib/libz.1.dylib. The dyld cache slide preserves
   offsets within a page. A different layout or any changed byte is a miss. */
/* Bound scratch space and interrupt latency. Larger calls lost at p95
   when a pending kick forced a second decode in the guest. */
enum { PAGE = 1 << HV_TLB_PAGE_BITS, LIMIT = 32 * 1024 };
static const struct {
    unsigned offset;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
} entries[] = {
    {0x34dc, { /* 15.6.1 (24G90) */
        0x1b, 0xb2, 0x28, 0xa1, 0xb1, 0xb6, 0x11, 0xa8, 0xfc, 0x1b, 0xfe, 0x11, 0x65, 0xf7, 0xca, 0x87,
        0xcb, 0x1c, 0x71, 0x25, 0x49, 0x07, 0x70, 0x94, 0x95, 0xef, 0x19, 0x05, 0xe7, 0x5d, 0x81, 0x1d,
    }},
    {0x04dc, { /* 15.8.3 (24H241) */
        0x10, 0xde, 0x8c, 0x00, 0x08, 0x21, 0x80, 0x3d, 0x31, 0x9d, 0x24, 0x82, 0xdc, 0xa7, 0x17, 0x71,
        0x0f, 0xed, 0x25, 0xeb, 0x8f, 0x03, 0x74, 0xa4, 0x2d, 0xf9, 0x79, 0xf9, 0x40, 0x34, 0x30, 0xe0,
    }},
};

int hv_native_entry(HvMachine *m, const HvBlock *b, const uint32_t *code, uint32_t avail) {
    unsigned off = b->va & (PAGE - 1);
    if (b->flags || b->va - 0x180000000ull >= 0x100000000ull ||
        avail < 2 || code[0] != 0xd503237f || code[1] != 0xd10083ff ||
        (b->pa & (PAGE - 1)) != off || (b->pa >> HV_TLB_PAGE_BITS) > UINT32_MAX ||
        m->trace || m->watch_pa || m->watch_va ||
        m->stop_pc != ~0ull || m->stop_pc2 != ~0ull) return 0;

    /* lookup() has protected the page against code writes. The ordinary
       block generation handles invalidation, including chained entries. */
    for (unsigned i = 0; i < sizeof entries / sizeof *entries; i++) {
        if (entries[i].offset != off) continue;
        const uint8_t *page = hv_phys_ptr(m, b->pa - off, PAGE);
        uint8_t hash[CC_SHA256_DIGEST_LENGTH];
        return page && page + off == (const uint8_t *)code &&
               CC_SHA256(page, PAGE, hash) && !memcmp(hash, entries[i].digest, sizeof hash);
    }
    return 0;
}

typedef struct {
    uint64_t va, pa;
    size_t n;
} Span;

/* The length word, then input and output, each possibly unaligned. Keep
   only guest addresses between the two short walk barriers. */
typedef struct {
    Span spans[1 + 2 * (LIMIT / PAGE + 1)];
    unsigned count, output;
} Plan;

static int user_range(uint64_t va, uint64_t n) {
    return va && n && n <= LIMIT && va <= (1ull << 48) - n;
}

static int entry_mapped(HvCpu *cpu, uint64_t pc, uint32_t page) {
    HvWalk w;
    hv_mmu_walk(cpu, pc, HV_ACC_EXEC, 0, &w);
    return !w.fsc && !w.w && w.attr == 0xff && (w.pa >> HV_TLB_PAGE_BITS) == page;
}

static int resolve(HvCpu *cpu, Span *span, HvAccess acc) {
    HvWalk w;
    hv_mmu_walk(cpu, span->va, acc, 0, &w);
    if (w.fsc || w.attr != 0xff || !hv_phys_ptr(cpu->m, w.pa, span->n)) return 0;
    if (acc == HV_ACC_WRITE) {
        HvRam *r = hv_ram_lookup(cpu->m, w.pa);
        size_t pg = (w.pa - r->pa) >> HV_TLB_PAGE_BITS;
        if (r->readonly || w.x || __atomic_load_n(&r->code_pages[pg], __ATOMIC_ACQUIRE)) return 0;
    }
    span->pa = w.pa;
    return 1;
}

static int append(HvCpu *cpu, Plan *p, uint64_t va, size_t len, HvAccess acc) {
    while (len) {
        size_t n = PAGE - (va & (PAGE - 1));
        if (n > len) n = len;
        Span span = {va, 0, n};
        if (p->count >= sizeof p->spans / sizeof *p->spans || !resolve(cpu, &span, acc)) return 0;
        /* Reject aliases even when the virtual addresses are disjoint. */
        for (unsigned i = 0; i < p->count; i++) {
            Span prev = p->spans[i];
            if (span.pa < prev.pa + prev.n && prev.pa < span.pa + n) return 0;
        }
        p->spans[p->count++] = span;
        va += n;
        len -= n;
    }
    return 1;
}

static void *ptr(HvCpu *cpu, Span span) {
    return hv_phys_ptr(cpu->m, span.pa, span.n);
}

static int snapshot(HvCpu *cpu, Plan *p, uint64_t pc, uint32_t page, Bytef *src, uLong *cap, HvNativeStats *s) {
    if (!entry_mapped(cpu, pc, page) || !append(cpu, p, cpu->x[1], sizeof *cap, HV_ACC_WRITE)) goto mapping;
    memcpy(cap, ptr(cpu, p->spans[0]), sizeof *cap);
    if (!user_range(cpu->x[0], *cap)) {
        s->unsupported++;
        return 0;
    }
    if (!append(cpu, p, cpu->x[2], cpu->x[3], HV_ACC_READ)) goto mapping;
    p->output = p->count;
    if (!append(cpu, p, cpu->x[0], *cap, HV_ACC_WRITE)) goto mapping;
    for (unsigned i = 1; i < p->output; i++) {
        Span span = p->spans[i];
        memcpy(src, ptr(cpu, span), span.n);
        src += span.n;
    }
    s->copied += cpu->x[3];
    return 1;
mapping:
    s->unmapped++;
    return 0;
}

/* Rewalk after zlib. A fault, remap or change to the input must leave even
   the first byte untouched. Once all checks pass there are no failure exits. */
static int commit(HvCpu *cpu, const Plan *p, uint64_t pc, uint32_t page, const Bytef *src,
                  const Bytef *out, uLong cap, uLong n, HvNativeStats *s) {
    if (!entry_mapped(cpu, pc, page)) goto mapping;
    for (unsigned i = 0; i < p->count; i++) {
        Span span = p->spans[i];
        int input = i && i < p->output;
        if (!resolve(cpu, &span, input ? HV_ACC_READ : HV_ACC_WRITE) || span.pa != p->spans[i].pa) goto mapping;
        if (!i && memcmp(ptr(cpu, span), &cap, sizeof cap)) goto mapping;
        if (input) {
            if (memcmp(ptr(cpu, span), src, span.n)) goto mapping;
            src += span.n;
        }
    }
    if (__atomic_load_n(&cpu->exit_req, __ATOMIC_ACQUIRE)) {
        s->interrupted++;
        return 0;
    }
    size_t left = n;
    for (unsigned i = p->output; i < p->count && left; i++) {
        Span span = p->spans[i];
        size_t len = span.n < left ? span.n : left;
        memcpy(ptr(cpu, span), out, len);
        out += len;
        left -= len;
    }
    memcpy(ptr(cpu, p->spans[0]), &n, sizeof n);
    s->copied += n;
    return 1;
mapping:
    s->unmapped++;
    return 0;
}

/* Darwin arm64 uncompress(Bytef *dst, uLongf *length, const Bytef *src,
   uLong size). All guest data is untrusted. No guest pointers, allocators
   or callbacks reach host zlib. Only success replaces the guest call. */
static int decompress(HvCpu *cpu, uint64_t pc, uint32_t page, HvNativeStats *s) {
    _Static_assert(sizeof(uLong) == 8, "Darwin LP64 zlib");
    uint64_t lr = cpu->x[30];
    if (!user_range(cpu->x[1], sizeof(uLong)) || (cpu->x[1] & 7) ||
        !user_range(cpu->x[2], cpu->x[3]) || !lr || lr >> 48 || (lr & 3) ||
        !(cpu->sctlr_el1 & 1) || ((cpu->tcr_el1 >> 14) & 3) != 2) {
        s->unsupported++;
        return 0;
    }
    if (__atomic_load_n(&cpu->exit_req, __ATOMIC_ACQUIRE)) {
        s->interrupted++;
        return 0;
    }
    Bytef *buf = malloc(cpu->x[3] + LIMIT);
    if (!buf) {
        s->failed++;
        return 0;
    }
    Bytef *out = buf + cpu->x[3];
    Plan p = {0};
    uLong cap;
    hv_mmu_bulk_begin(cpu);
    int ok = snapshot(cpu, &p, pc, page, buf, &cap, s);
    hv_mmu_bulk_end(cpu);
    if (ok && __atomic_load_n(&cpu->exit_req, __ATOMIC_ACQUIRE)) {
        s->interrupted++;
        ok = 0;
    }
    if (ok) {
        uLong n = cap;
        uint64_t start = mach_absolute_time();
        int rc = uncompress(out, &n, buf, cpu->x[3]);
        s->zlib_ticks += mach_absolute_time() - start;
        if (rc != Z_OK || n > cap) {
            s->failed++;
            ok = 0;
        } else {
            hv_mmu_bulk_begin(cpu);
            ok = commit(cpu, &p, pc, page, buf, out, cap, n, s);
            hv_mmu_bulk_end(cpu);
            if (ok) {
                /* A different CPU could have translated an alias meanwhile. */
                hv_dma_written(cpu->m, p.spans[0].pa, sizeof n);
                for (unsigned i = p.output; i < p.count; i++)
                    hv_dma_written(cpu->m, p.spans[i].pa, p.spans[i].n);
                s->handled++;
                s->bytes += n;
                cpu->x[0] = Z_OK;
                cpu->pc = lr;
                cpu->exit_reason = HV_EXIT_BRANCH;
            }
        }
    }
    free(buf);
    return ok;
}

int hv_native_call(HvCpu *cpu, uint64_t pc, uint32_t physical_page) {
    if (hv_knob[HV_K_NATIVE_CALLS] != 1 || cpu->el || !cpu->pc_state ||
        (cpu->cpacr_el1 & (3u << 20)) != (3u << 20)) return 0;
    HvNativeStats *s = &hv_cpu_stats(cpu)->native;
    uint64_t start = mach_absolute_time();
    s->calls++;
    hv_fp_leave(cpu);
    int ok = decompress(cpu, pc, physical_page, s);
    hv_fp_enter(cpu);
    s->ticks += mach_absolute_time() - start;
    return ok;
}

void hv_native_report(const HvNativeStats *now, const HvNativeStats *last) {
    if (now->calls == last->calls) return;
#define DELTA(field) ((unsigned long long)(now->field - last->field))
    fprintf(stderr, "  native uncompress: %llu/%llu calls, %llu bytes, %llu copied, %llu unsupported, "
            "%llu mapping, %llu interrupted, %llu failed, %.3f ms in helper (%.3f zlib)\n",
            DELTA(handled), DELTA(calls), DELTA(bytes), DELTA(copied), DELTA(unsupported),
            DELTA(unmapped), DELTA(interrupted), DELTA(failed), DELTA(ticks) / 24e3, DELTA(zlib_ticks) / 24e3);
#undef DELTA
}
