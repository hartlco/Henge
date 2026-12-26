#include "native_calls.h"

#include <Accelerate/Accelerate.h>
#include <CommonCrypto/CommonDigest.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "dispatch.h"
#include "mmu.h"
#include "translate.h"

/* Bound scratch space and interrupt latency. Larger calls lost at p95
   when a pending kick forced a second decode in the guest. */
enum { PAGE = 1 << HV_TLB_PAGE_BITS, LIMIT = 32 * 1024 };

/* The dyld cache slide preserves offsets within each page. Match the
   complete page at translation time for both substitution and profiling. */
static const struct {
    unsigned offset, second, op;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
} entries[] = {
    /* uncompress in /usr/lib/libz.1.dylib */
    {0x34dc, 0xd10083ff, HV_OP_NATIVE, { /* 15.6.1 (24G90) */
        0x1b, 0xb2, 0x28, 0xa1, 0xb1, 0xb6, 0x11, 0xa8, 0xfc, 0x1b, 0xfe, 0x11, 0x65, 0xf7, 0xca, 0x87,
        0xcb, 0x1c, 0x71, 0x25, 0x49, 0x07, 0x70, 0x94, 0x95, 0xef, 0x19, 0x05, 0xe7, 0x5d, 0x81, 0x1d,
    }},
    {0x04dc, 0xd10083ff, HV_OP_NATIVE, { /* 15.8.3 (24H241) */
        0x10, 0xde, 0x8c, 0x00, 0x08, 0x21, 0x80, 0x3d, 0x31, 0x9d, 0x24, 0x82, 0xdc, 0xa7, 0x17, 0x71,
        0x0f, 0xed, 0x25, 0xeb, 0x8f, 0x03, 0x74, 0xa4, 0x2d, 0xf9, 0x79, 0xf9, 0x40, 0x34, 0x30, 0xe0,
    }},
    /* vImageConvert_AnyToAny in Accelerate */
    {0x08b8, 0xa9ba6ffc, HV_OP_VIMAGE_PROFILE, { /* 15.6.1 (24G90) */
        0xac, 0xb1, 0xfb, 0x39, 0x85, 0xe2, 0xfd, 0xed, 0x35, 0xc3, 0x4c, 0xd5, 0x34, 0xb7, 0x12, 0xd7,
        0x56, 0x78, 0xef, 0xb0, 0x93, 0x1e, 0xaa, 0x25, 0x13, 0x9a, 0x91, 0x3c, 0xed, 0xd6, 0x39, 0x14,
    }},
    {0x08b8, 0xa9ba6ffc, HV_OP_VIMAGE_PROFILE, { /* 15.8.3 (24H241) */
        0x71, 0x18, 0xb2, 0x09, 0xab, 0xdf, 0xc2, 0x8f, 0xc9, 0x0f, 0x47, 0x38, 0x3c, 0xe8, 0xb2, 0xde,
        0xae, 0x63, 0x6a, 0x73, 0xf2, 0x2d, 0xc0, 0x86, 0xc4, 0x48, 0xa9, 0x29, 0x31, 0x50, 0x6b, 0xf7,
    }},
    /* vImageConverter_CreateWithCGImageFormat */
    {0x38ac, 0xd102c3ff, HV_OP_VIMAGE_FORMAT, { /* 15.6.1 (24G90) */
        0x51, 0x9c, 0x14, 0xa1, 0x4f, 0xa0, 0xbc, 0x3a, 0x63, 0xc3, 0x0f, 0x27, 0xc3, 0x97, 0x4f, 0x0a,
        0x5c, 0x5a, 0xd0, 0x66, 0x85, 0x52, 0xa5, 0x8b, 0xc0, 0x09, 0x70, 0xcd, 0xc7, 0x3d, 0x90, 0x6c,
    }},
    {0x38ac, 0xd102c3ff, HV_OP_VIMAGE_FORMAT, { /* 15.8.3 (24H241) */
        0xc1, 0x78, 0x98, 0x18, 0x55, 0xed, 0x21, 0x81, 0x16, 0xd2, 0x61, 0xc4, 0x87, 0x99, 0x61, 0x7c,
        0x0c, 0x3a, 0x73, 0x4a, 0xed, 0x32, 0x06, 0x8b, 0x31, 0x12, 0x58, 0x84, 0xbb, 0xf4, 0xa7, 0xd6,
    }},
    /* vImageConverter_CreateWithCGColorConversionInfo */
    {0x0a64, 0xd10303ff, HV_OP_VIMAGE_INFO, { /* 15.6.1 (24G90) */
        0x3e, 0xf3, 0x94, 0x2a, 0xd4, 0x08, 0xe5, 0x0b, 0x49, 0xb7, 0xc3, 0x6b, 0x33, 0xbb, 0x7a, 0x06,
        0xc9, 0xf3, 0x3b, 0xb1, 0xe5, 0x73, 0x9c, 0xb1, 0xd3, 0xe4, 0x5b, 0xfd, 0x7b, 0x58, 0xff, 0x49,
    }},
    {0x0a8c, 0xd10303ff, HV_OP_VIMAGE_INFO, { /* 15.8.3 (24H241) */
        0xf9, 0x88, 0x0d, 0xe8, 0x4d, 0x5a, 0x36, 0x2a, 0x4f, 0x61, 0x07, 0x99, 0x1f, 0xa7, 0x16, 0x2e,
        0x3e, 0x12, 0x7d, 0xca, 0x1a, 0x41, 0x59, 0x37, 0xb5, 0xb3, 0x95, 0xa0, 0xcc, 0xd8, 0x08, 0x5e,
    }},
};

int hv_native_entry(HvMachine *m, const HvBlock *b, const uint32_t *code, uint32_t avail) {
    unsigned off = b->va & (PAGE - 1);
    if (b->flags || b->va - 0x180000000ull >= 0x100000000ull ||
        avail < 2 || code[0] != 0xd503237f ||
        (b->pa & (PAGE - 1)) != off || (b->pa >> HV_TLB_PAGE_BITS) > UINT32_MAX ||
        m->trace || m->watch_pa || m->watch_va ||
        m->stop_pc != ~0ull || m->stop_pc2 != ~0ull) return 0;

    /* lookup() has protected the page against code writes. The ordinary
       block generation handles invalidation, including chained entries. */
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    int hashed = 0;
    for (unsigned i = 0; i < sizeof entries / sizeof *entries; i++) {
        if (entries[i].offset != off || entries[i].second != code[1]) continue;
        int knob = entries[i].op == HV_OP_NATIVE ? HV_K_NATIVE_CALLS : HV_K_PROFILE_VIMAGE;
        if (hv_knob[knob] != 1) continue;
        if (!hashed) {
            const uint8_t *page = hv_phys_ptr(m, b->pa - off, PAGE);
            if (!page || page + off != (const uint8_t *)code || !CC_SHA256(page, PAGE, hash)) return 0;
            hashed = 1;
        }
        if (!memcmp(hash, entries[i].digest, sizeof hash)) return entries[i].op;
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
    hv_mmu_walk(cpu, pc, HV_ACC_EXEC, cpu->el, &w);
    return !w.fsc && !w.w && w.attr == 0xff && (w.pa >> HV_TLB_PAGE_BITS) == page;
}

static int resolve(HvCpu *cpu, Span *span, HvAccess acc) {
    HvWalk w;
    hv_mmu_walk(cpu, span->va, acc, cpu->el, &w);
    if (w.fsc || w.attr != 0xff || !hv_phys_ptr(cpu->m, w.pa, span->n)) return 0;
    if (acc == HV_ACC_WRITE) {
        HvRam *r = hv_ram_lookup(cpu->m, w.pa);
        size_t pg = (w.pa - r->pa) >> HV_TLB_PAGE_BITS;
        if (r->readonly || w.x || __atomic_load_n(&r->code_pages[pg], __ATOMIC_ACQUIRE)) return 0;
    }
    span->pa = w.pa;
    return 1;
}

/* An aligned kernel word can't straddle a page. Only keep its host
   pointer inside the walk barrier, never across the device lock. */
static uint64_t *fs_word(HvCpu *cpu, uint64_t addr, HvAccess acc, uint64_t *pa) {
    Span s = {.va = addr, .n = 8};
    if ((addr & 7) || addr >> 48 != 0xffff || !resolve(cpu, &s, acc)) return NULL;
    if (pa) *pa = s.pa;
    return hv_phys_ptr(cpu->m, s.pa, 8);
}

enum { VA_CREATE_TIME = 1u << 12 }; /* VNODE_ATTR_va_create_time */

/* FSNode.nodeid and its cached fuse_attr.ino identify one file on this
   VM's share. Recheck both and the request after dropping the walk barrier. */
static uint64_t shared_request(HvCpu *cpu, uint64_t *ino) {
    uint64_t *active = fs_word(cpu, cpu->x[21] + 8, HV_ACC_READ, NULL);
    if (!active || !(*active & VA_CREATE_TIME)) return 0;
    uint64_t *id = fs_word(cpu, cpu->x[19] + 8, HV_ACC_READ, NULL);
    uint64_t *fileid = fs_word(cpu, cpu->x[19] + 0x60, HV_ACC_READ, NULL);
    if (!id || !fileid) return 0;
    *ino = *fileid;
    return *id;
}

void hv_shared_getattr(HvCpu *cpu, uint64_t pc, uint32_t physical_page) {
    HvMachine *m = cpu->m;
    if (cpu->el != 1 || !m->shared_birthtime) return;
    uint64_t attr = cpu->x[21], ino, stamp[2];
    hv_mmu_bulk_begin(cpu);
    uint64_t id = shared_request(cpu, &ino);
    hv_mmu_bulk_end(cpu);
    if (!id || !m->shared_birthtime(m->shared_files, id, ino, stamp)) return;

    hv_mmu_bulk_begin(cpu);
    uint64_t pa[3], again;
    uint64_t *supported = fs_word(cpu, attr, HV_ACC_WRITE, &pa[0]);
    uint64_t *sec = fs_word(cpu, attr + 0x60, HV_ACC_WRITE, &pa[1]);
    uint64_t *nsec = fs_word(cpu, attr + 0x68, HV_ACC_WRITE, &pa[2]);
    int ok = supported && sec && nsec && !(*supported & VA_CREATE_TIME) && entry_mapped(cpu, pc, physical_page) &&
             shared_request(cpu, &again) == id && again == ino;
    if (ok) {
        *sec = stamp[0];
        *nsec = stamp[1];
        *supported |= VA_CREATE_TIME;
    }
    hv_mmu_bulk_end(cpu);
    if (ok) for (int i = 0; i < 3; i++) hv_dma_written(m, pa[i], 8);
}

/* VNOPSetAttr has already tested writability. x22 is the vnode_attr,
   w21 the FUSE valid bits, w23 the number of attributes being changed.
   The driver still issues its own request and returns its normal error. */
void hv_shared_setattr(HvCpu *cpu, uint64_t pc, uint32_t physical_page) {
    if (cpu->el != 1 || !cpu->m->shared_birthtime || !(cpu->x[8] & VA_CREATE_TIME)) return;
    uint64_t attr = cpu->x[22], req = cpu->sp + 0x70;
    hv_mmu_bulk_begin(cpu);
    uint64_t pa[4];
    uint64_t *active = fs_word(cpu, attr + 8, HV_ACC_READ, NULL);
    uint64_t *sec = fs_word(cpu, attr + 0x60, HV_ACC_READ, NULL);
    uint64_t *nsec = fs_word(cpu, attr + 0x68, HV_ACC_READ, NULL);
    uint64_t *supported = fs_word(cpu, attr, HV_ACC_WRITE, &pa[0]);
    uint64_t *flags = fs_word(cpu, req, HV_ACC_WRITE, &pa[1]);
    uint64_t *uid = fs_word(cpu, req + 72, HV_ACC_WRITE, &pa[2]);
    uint64_t *gid = fs_word(cpu, req + 80, HV_ACC_WRITE, &pa[3]);
    int ok = active && *active == cpu->x[8] && sec && nsec && *nsec < 1000000000 &&
             supported && flags && *flags == cpu->x[21] && uid && !(uint32_t)*uid && gid && !(*gid >> 32) &&
             entry_mapped(cpu, pc, physical_page);
    if (ok) {
        uint64_t time = *sec, ns = *nsec;
        cpu->x[21] |= HV_FATTR_BIRTHTIME;
        *flags = cpu->x[21] | (time << 32);
        *uid |= time >> 32;
        *gid |= ns << 32;
        *supported |= VA_CREATE_TIME;
        cpu->x[23]++;
    }
    hv_mmu_bulk_end(cpu);
    if (ok) for (int i = 0; i < 4; i++) hv_dma_written(cpu->m, pa[i], 8);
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

/* Copy only the public LP64 descriptors. Never follow color spaces, decode
   arrays, converter objects, scratch or pixel data. A descriptor can span
   noncontiguous pages. The two descriptors may alias. */
typedef struct {
    uint64_t data, height, width, row_bytes;
} ImagePlane;

typedef struct {
    uint32_t bpc, bpp;
    uint64_t space;
    uint32_t bitmap, version;
    uint64_t decode;
    uint32_t intent;
} ImageFormat;
_Static_assert(sizeof(ImageFormat) == sizeof(vImage_CGImageFormat) &&
               offsetof(ImageFormat, intent) == offsetof(vImage_CGImageFormat, renderingIntent), "LP64 format");

static int read_descriptor(HvCpu *cpu, uint64_t va, void *out, size_t size) {
    Plan p = {0};
    if ((va & 7) || !user_range(va, size) || !append(cpu, &p, va, size, HV_ACC_READ)) return 0;
    uint8_t *dst = out;
    for (unsigned i = 0; i < p.count; i++) {
        memcpy(dst, ptr(cpu, p.spans[i]), p.spans[i].n);
        dst += p.spans[i].n;
    }
    return 1;
}

static int read_plane(HvCpu *cpu, uint64_t va, ImagePlane *plane) {
    return read_descriptor(cpu, va, plane, sizeof *plane) &&
           plane->data && plane->row_bytes && plane->height && plane->width &&
           plane->width <= UINT32_MAX / plane->height;
}

static int read_format(HvCpu *cpu, uint64_t va, ImageFormat *f) {
    return read_descriptor(cpu, va, f, sizeof *f) && !f->version && f->bpc && f->bpc <= 64 &&
           f->bpp >= f->bpc && f->bpp <= 512 && f->intent <= 4 && !(f->bitmap & ~0xffffu);
}

static void count_format(HvVImageStats *s, int info, int readable) {
    if (info) s->infos++;
    else s->formats++;
    s->bad_format += !readable;
}

/* Compare just the previous observed wide row on this CPU. Matching an
   opaque handle is evidence of reuse, never authority to replace a call.
   Only count complete, disjoint strips in which BOTH planes advance. */
static void count_conversion(HvVImageStats *s, int query, int readable, const ImagePlane *src,
                             const ImagePlane *dst, int scratch, const HvVImageHistory *prev,
                             const HvVImageKey *key, uint64_t *run) {
    s->calls++;
    if (query) {
        s->queries++;
        return;
    }
    *run = 0;
    if (!readable) {
        s->unreadable++;
        return;
    }
    uint64_t pixels = dst->width * dst->height;
    s->pixels += pixels;
    s->rows += dst->height == 1;
    s->in_place += src->data == dst->data;
    s->scratch += scratch;
    if (pixels <= 512) s->tiny++;
    else if (pixels <= 16384) s->medium++;
    else s->large++;
    if (src->height != 1 || dst->height != 1 || src->width != dst->width || dst->width <= 512) return;
    s->wide++;
    *run = 1;
    if (!prev->run || !key->converter || memcmp(key, &prev->key, sizeof *key)) return;
    s->repeat++;
    s->same_src += src->data == prev->src;
    s->same_dst += dst->data == prev->dst;
    int a = src->data > prev->src && src->data - prev->src == src->row_bytes;
    int b = dst->data > prev->dst && dst->data - prev->dst == dst->row_bytes;
    s->next_src += a;
    s->next_dst += b;
    if (a && b) {
        s->both_next++;
        *run = prev->run + 1;
        s->strips16 += *run % 16 == 0;
    }
    s->both_prev += src->data < prev->src && prev->src - src->data == src->row_bytes &&
                    dst->data < prev->dst && prev->dst - dst->data == dst->row_bytes;
}

static int process_group(HvCpu *cpu, int *unknown) {
    char name[24];
    if (!cpu->m->vimage_procs[0][0]) return 0;
    if (!hv_guest_process(cpu, name)) {
        *unknown = 1;
        return 0;
    }
    for (int i = 0; i < HV_VIMAGE_GROUPS; i++) {
        const char *prefix = cpu->m->vimage_procs[i];
        if (!*prefix) break;
        if (!strncmp(name, prefix, strlen(prefix))) return i + 1;
    }
    return 0;
}

void hv_vimage_observe(HvCpu *cpu, uint64_t pc, uint32_t page, unsigned op) {
    if (hv_knob[HV_K_PROFILE_VIMAGE] != 1 || cpu->el || !cpu->pc_state ||
        !(cpu->sctlr_el1 & 1) || ((cpu->tcr_el1 >> 14) & 3) != 2) return;
    HvVImageHistory *h = &cpu->pc_state->vimage;
    uint64_t epoch = __atomic_load_n(&cpu->m->vimage_epoch, __ATOMIC_RELAXED);
    if (h->key.epoch != epoch) {
        *h = (HvVImageHistory){0};
        h->key.epoch = epoch;
    }
    int conversion = op == HV_OP_VIMAGE_PROFILE, info = op == HV_OP_VIMAGE_INFO;
    int query = cpu->x[4] & kvImageGetTempBufferSize;
    ImagePlane src = {0}, dst = {0};
    ImageFormat a, b;
    int readable = 0, unknown = 0;
    hv_fp_leave(cpu);
    hv_mmu_bulk_begin(cpu);
    int mapped = entry_mapped(cpu, pc, page);
    int group = mapped ? process_group(cpu, &unknown) : 0;
    if (mapped && conversion && !query)
        readable = read_plane(cpu, cpu->x[1], &src) && read_plane(cpu, cpu->x[2], &dst);
    if (mapped && !conversion)
        readable = read_format(cpu, cpu->x[info], &a) && read_format(cpu, cpu->x[info + 1], &b);
    hv_mmu_bulk_end(cpu);
    HvStats *stats = hv_cpu_stats(cpu);
    if (!mapped) {
        h->run = 0;
    } else if (conversion) {
        HvVImageKey key = {epoch, cpu->ttbr0_el1, cpu->tpidr_el1, cpu->x[30], cpu->x[0],
                           (uint32_t)cpu->x[4], dst.width, src.row_bytes, dst.row_bytes};
        uint64_t run = h->run;
        stats->vimage_unknown += unknown;
        count_conversion(&stats->vimage[0], query, readable, &src, &dst, cpu->x[3] != 0, h, &key, &run);
        if (group)
            count_conversion(&stats->vimage[group], query, readable, &src, &dst, cpu->x[3] != 0, h, &key, &run);
        if (!query) {
            h->key = key;
            h->src = src.data;
            h->dst = dst.data;
            h->run = run;
        }
    } else {
        h->run = 0;
        count_format(&stats->vimage[0], info, readable);
        if (group) count_format(&stats->vimage[group], info, readable);
        /* At most 16 samples per selected group, CPU and marker interval.
           No guest addresses or color profile contents in the log. */
        if (group && readable && h->samples[group] < 16) {
            h->samples[group]++;
            fprintf(stderr, "vImage format group %d info %d src %u/%u/%04x/%u dst %u/%u/%04x/%u "
                    "same_space %d decode %d\n", group, info, a.bpc, a.bpp, a.bitmap, a.intent,
                    b.bpc, b.bpp, b.bitmap, b.intent, a.space && a.space == b.space, !!(a.decode || b.decode));
        }
    }
    hv_fp_enter(cpu);
}

void hv_vimage_mark(HvMachine *m, int mark) {
    __atomic_add_fetch(&m->vimage_epoch, 1, __ATOMIC_RELAXED);
    HvStats total;
    hv_stats_total(m, &total);
    for (int i = HV_VIMAGE_GROUPS; i >= 0; i--) {
        const HvVImageStats *s = &total.vimage[i];
        if (i && !s->calls && !s->formats && !s->infos) continue;
        /* Print the overall counts last so readers can acknowledge the marker. */
        fprintf(stderr, "vImage %s %d: group %d calls %llu queries %llu unreadable %llu tiny %llu medium %llu "
                "large %llu pixels %llu rows %llu in_place %llu scratch %llu unknown %llu "
                "wide %llu repeat %llu same_src %llu same_dst %llu next_src %llu next_dst %llu "
                "both_next %llu both_prev %llu strips16 %llu formats %llu infos %llu bad_format %llu\n",
                i ? "detail" : "mark", mark, i, s->calls, s->queries, s->unreadable, s->tiny, s->medium,
                s->large, s->pixels, s->rows, s->in_place, s->scratch, total.vimage_unknown,
                s->wide, s->repeat, s->same_src, s->same_dst, s->next_src, s->next_dst,
                s->both_next, s->both_prev, s->strips16, s->formats, s->infos, s->bad_format);
    }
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
