#include "virtio_balloon.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#define INFLATEQ 0
#define DEFLATEQ 1
#define HOST_PAGE 0x4000ull
#define PFN_SHIFT 12 /* the protocol's page, whatever the guest's own is */
/* macOS's AppleVirtIOBalloon mixes units. It inflates or deflates by (num_pages - what it holds) of its own 16 KB
   pages, but counts what it holds (and actual) in 4 KB pages, as the spec says. Left alone, a target of N reads as
   N 16 KB pages, which it inflates, then holds 4N and finds it holds too much, so it tries to deflate 3N, which
   fails; and the next target is measured against 4N. So the host keeps num_pages equal to actual while nothing
   is wanted (the driver then sees nothing to do), and asks for D 16 KB pages more as actual + D. (Its deflate
   fails whatever is asked, so the host never asks for one: see hv_virtio_balloon_poll.) */
#define TARGET_SHIFT 14
#define STEP_PAGES ((1u << 30) >> TARGET_SHIFT) /* at most 1 GB more at a time: one request stays within
                                                   HV_VIRTQ_MAX_SEGS descriptors (macOS: 16 KB of page numbers each) */
#define REST_NS 3000000000ull
#define CFG_NUM_PAGES 0
#define CFG_ACTUAL 4
#define MAX_PFNS 4096

/* Host pages [off, off + len) of guest RAM are no longer the guest's: give them back to the OS. A file's
   pages go at once (a hole); anonymous memory is marked reusable, which the kernel drops before compressing
   anything under memory pressure (measured on the Mac: given-back pages were dropped, kept pages compressed). */
static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void give_back(HvVirtioBalloon *b, uint64_t off, uint64_t len) {
    int bad;
    if (b->ram_fd >= 0) {
        struct fpunchhole ph = {.fp_flags = 0, .reserved = 0, .fp_offset = (off_t)off, .fp_length = (off_t)len};
        bad = fcntl(b->ram_fd, F_PUNCHHOLE, &ph) != 0;
        if (!bad) msync(b->ram + off, len, MS_INVALIDATE);
    } else {
        bad = madvise(b->ram + off, len, MADV_FREE_REUSABLE) != 0;
    }
    if (bad) {
        if (b->failed++ < 4) fprintf(stderr, "hengevm: balloon: giving back %llu KB at +%llx failed: %s\n",
                                     (unsigned long long)(len >> 10), (unsigned long long)off, strerror(errno));
    } else {
        b->given_back += len / HOST_PAGE;
    }
}

static void take_back(HvVirtioBalloon *b, uint64_t off, uint64_t len) {
    if (b->ram_fd < 0) madvise(b->ram + off, len, MADV_FREE_REUSE); /* the guest has them again: count them as used */
    b->taken_back += len / HOST_PAGE;
}

/* One element's page numbers, coalesced into runs of whole host pages. A driver may list the four 4 KB quarters
   of each 16 KB page, or (thinking in its own page size) only the first: both are handled, the second when no
   page number in the element has a quarter other than 0. */
static void handle_pfns(HvVirtioBalloon *b, const uint32_t *pfn, uint32_t n, int inflate);

/* All of an element's page numbers, MAX_PFNS at a time (macOS sends up to 2 MB of them in one). */
static void handle(HvVirtioBalloon *b, const HvVirtqElem *e, int inflate) {
    static uint32_t pfn[MAX_PFNS];
    for (uint32_t off = 0;; off += sizeof pfn) {
        uint32_t bytes = hv_virtq_read(&b->vio, e, off, pfn, sizeof pfn);
        if (bytes >= 4) handle_pfns(b, pfn, bytes / 4, inflate);
        if (bytes < sizeof pfn) break;
    }
}

static void handle_pfns(HvVirtioBalloon *b, const uint32_t *pfn, uint32_t n, int inflate) {
    int whole_pages = 1; /* every page number is the first quarter of a host page */
    for (uint32_t i = 0; i < n; i++)
        if (pfn[i] & 3) { whole_pages = 0; break; }
    if (!b->told_pattern && n) {
        b->told_pattern = 1;
        fprintf(stderr, "hengevm: balloon: the guest lists %s (first %u: %x %x %x %x)\n",
                whole_pages ? "one page number per 16 KB page" : "4 KB page numbers", n,
                pfn[0], n > 1 ? pfn[1] : 0, n > 2 ? pfn[2] : 0, n > 3 ? pfn[3] : 0);
    }
    if (inflate) b->inflated_pfns += n; else b->deflated_pfns += n;
    uint64_t run_off = 0, run_len = 0;
    uint64_t page = ~0ull;
    uint32_t quarters = 0;
    for (uint32_t i = 0; i <= n; i++) {
        uint64_t pa = i < n ? (uint64_t)pfn[i] << PFN_SHIFT : 0;
        uint64_t this_page = i < n ? (pa & ~(HOST_PAGE - 1)) : ~1ull;
        if (this_page != page) { /* the page before is complete, or not */
            if (page != ~0ull) {
                int whole = whole_pages || quarters == 0xf;
                if (whole && page >= b->ram_pa && page + HOST_PAGE <= b->ram_pa + b->ram_size) {
                    uint64_t off = page - b->ram_pa;
                    if (run_len && run_off + run_len == off) run_len += HOST_PAGE;
                    else {
                        if (run_len) (inflate ? give_back : take_back)(b, run_off, run_len);
                        run_off = off, run_len = HOST_PAGE;
                    }
                } else if (!whole) b->partial++;
                else b->out_of_ram++;
            }
            page = this_page, quarters = 0;
        }
        if (i < n) quarters |= 1u << ((pa >> PFN_SHIFT) & 3);
    }
    if (run_len) (inflate ? give_back : take_back)(b, run_off, run_len);
}

static void notify(HvVirtio *v, int q) {
    HvVirtioBalloon *b = v->dev;
    if (q != INFLATEQ && q != DEFLATEQ) return;
    static HvVirtqElem e;
    int any = 0, r;
    uint32_t actual;
    memcpy(&actual, v->config + CFG_ACTUAL, 4);
    while ((r = hv_virtq_pop(v, q, &e)) > 0) {
        handle(b, &e, q == INFLATEQ);
        /* The used length is what the driver counts: macOS's AppleVirtIOBalloon adds used length / 4 page numbers to
           num_pages actual and only then asks for the next batch (0, the spec's value for a buffer the device only
           reads, left it at 0 after the first batch). */
        uint32_t bytes = 0;
        for (int i = 0; i < e.nseg; i++) if (!e.seg[i].write) bytes += e.seg[i].len;
        hv_virtq_push(v, q, &e, bytes);
        actual = q == INFLATEQ ? actual + bytes / 4 : actual > bytes / 4 ? actual - bytes / 4 : 0;
        any = 1;
    }
    if (!any) return;
    /* What the driver will count once it sees these, as num_pages: on the interrupt it looks again and finds
       nothing more to do (see TARGET_SHIFT). The poll asks for the next step. */
    memcpy(v->config + CFG_NUM_PAGES, &actual, 4);
    hv_virtio_interrupt(v);
}

static void config_write(HvVirtio *v, uint32_t off, uint64_t val, unsigned size) {
    HvVirtioBalloon *b = v->dev;
    if (off < CFG_ACTUAL || off + size > CFG_ACTUAL + 4) return; /* num_pages is the host's */
    memcpy(v->config + off, &val, size);
    b->counted_at = now_ns(); /* see hv_virtio_balloon_poll */
    uint32_t actual;
    memcpy(&actual, v->config + CFG_ACTUAL, 4);
    static uint32_t last_told;
    /* every 256 MB of change, and the first */
    if (!last_told || (actual > last_told ? actual - last_told : last_told - actual) >= (256u << 20) >> PFN_SHIFT) {
        last_told = actual ? actual : 1;
        fprintf(stderr, "hengevm: balloon: the guest has given %u MB of the %u MB asked; %llu MB back to the OS so far\n",
                actual >> (20 - PFN_SHIFT), b->applied >> (20 - TARGET_SHIFT),
                (unsigned long long)((b->given_back - b->taken_back) * HOST_PAGE >> 20));
    }
}

HvVirtioBalloon *hv_virtio_balloon_create(HvMachine *m, HvPcie *bus, uint8_t *ram, uint64_t ram_pa, uint64_t ram_size, int ram_fd) {
    HvVirtioBalloon *b = calloc(1, sizeof *b);
    HvVirtio *v = &b->vio;
    hv_virtio_init(v, m, 5, 0x058000, 2, 0); /* memory controller, other; VERSION_1 only */
    v->dev = b;
    v->notify = notify;
    v->config_write = config_write;
    v->config_len = 8;
    b->ram = ram, b->ram_pa = ram_pa, b->ram_size = ram_size, b->ram_fd = ram_fd;
    hv_virtio_enable_msix(v, 3); /* config, inflate, deflate: macOS hears of a new target only this way */
    hv_pcie_attach(bus, &v->pci);
    return b;
}

void hv_virtio_balloon_set_target(HvVirtioBalloon *b, uint64_t bytes) {
    if (!b) return;
    uint64_t pages = (bytes > b->ram_size ? b->ram_size : bytes) >> TARGET_SHIFT;
    __atomic_store_n(&b->target, (uint32_t)pages, __ATOMIC_RELEASE);
}

uint64_t hv_virtio_balloon_actual(const HvVirtioBalloon *b) {
    if (!b) return 0;
    uint32_t actual;
    memcpy(&actual, b->vio.config + CFG_ACTUAL, 4);
    return (uint64_t)actual << PFN_SHIFT;
}

void hv_virtio_balloon_poll(HvVirtioBalloon *b) {
    if (!b) return;
    if (!(b->vio.status & 4)) { /* the driver is not running (yet, or again: the Mac restarted and has all its memory) */
        uint32_t zero = 0, actual;
        memcpy(&actual, b->vio.config + CFG_ACTUAL, 4);
        if (actual) {
            fprintf(stderr, "hengevm: balloon: the Mac restarted with all its memory (it had handed over %u MB)\n", actual >> (20 - PFN_SHIFT));
            memcpy(b->vio.config + CFG_ACTUAL, &zero, 4);
            memcpy(b->vio.config + CFG_NUM_PAGES, &zero, 4);
            __atomic_store_n(&b->target, 0, __ATOMIC_RELEASE);
            b->applied = 0, b->counted_at = 0;
        }
        return;
    }
    uint32_t goal = __atomic_load_n(&b->target, __ATOMIC_ACQUIRE), actual, asked;
    memcpy(&actual, b->vio.config + CFG_ACTUAL, 4);
    memcpy(&asked, b->vio.config + CFG_NUM_PAGES, 4);
    if (asked != actual && goal == b->applied) return; /* a step is under way */
    /* and a few seconds' rest after one: macOS takes a while to file the pages away after counting them (a
       gigabyte's worth of records, merged), and a new target that comes meanwhile is inflated but its answer lost
       (the driver never counts those pages, then thinks it holds more than it does, and later steps go wrong) */
    if (b->counted_at && now_ns() - b->counted_at < REST_NS) return;
    uint32_t held = actual >> (TARGET_SHIFT - PFN_SHIFT), want = goal;
    /* macOS never gives pages back (its deflate fails before it hands the device anything, with any size asked:
       lab, macOS 15), and a request it drops would leave a step under way for good. The guest has them again
       when it restarts. */
    if (goal < held) {
        if (b->applied != want) fprintf(stderr, "hengevm: balloon: %u MB wanted, but macOS keeps what it has given (%u MB) until it restarts\n",
                                        goal >> (20 - TARGET_SHIFT), held >> (20 - TARGET_SHIFT));
        goal = held;
    }
    b->applied = want;
    if (goal == held) {
        memcpy(b->vio.config + CFG_NUM_PAGES, &actual, 4); /* nothing to do, nothing to tell */
        return;
    }
    /* at most a step more: the rest once the guest has done this much */
    int64_t d = (int64_t)goal - held;
    if (d > STEP_PAGES) d = STEP_PAGES;
    asked = (uint32_t)((int64_t)actual + d);
    memcpy(b->vio.config + CFG_NUM_PAGES, &asked, 4);
    fprintf(stderr, "hengevm: balloon: asking the guest for %u MB (%u MB more; wanted %u MB)\n",
            (uint32_t)(held + d) >> (20 - TARGET_SHIFT), (uint32_t)d >> (20 - TARGET_SHIFT), goal >> (20 - TARGET_SHIFT));
    hv_virtio_config_changed(&b->vio);
}
