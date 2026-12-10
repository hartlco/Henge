#include "dt_fixup.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* See dt_fixup.h. A background thread (hv_dt_fixup_run) scans guest RAM while
   iBoot runs, so a pass over even 8 GB never stalls the guest's CPU. It looks
   two ways: the tree's magic (page-aligned anywhere, 16-byte aligned in the low
   heap), and the exact address boot_args names (DeviceTreeP) — the final blob
   the kernel takes, wherever iBoot put it. Once boot_args names it, that one
   blob is re-patched every millisecond until the caller stops us at the first
   GPU frame, by which point the kernel has the tree in its registry. */

#define STOCK_NAME "Apple Virtual Machine 1"
#define STOCK_MODEL "VirtualMac2,1"
#define SCAN_WINDOW (256ull << 20)
#define SCAN_EVERY 0.05
#define GIVE_UP 120.0
#define HPAGE 0x4000ull

static uint8_t *ram;
static uint64_t ram_size, ram_base;
static char want_name[32], want_model[32];
static int hide_vmm, vmm_now; /* /defaults/vmm-present 1 -> 0, hide_vmm seconds after the watch starts; see vmm() */
static _Atomic int active; /* the scan thread reads it; stop() clears it from the guest thread */
static int total_changed, diag;
static double started, last_pass;
static uint64_t tracked[8];
static int ntracked;
static uint64_t final_off, final_len; /* the tree boot_args names, once known */
static int have_final, final_adt; /* final_adt: Apple's magic-less ADT, not an FDT blob */
static uint64_t passes, magic_seen, magic_valid, string_hits; /* what the scan saw, for the stop summary */
static int magic_logged, ba_logged;
/* The scan thread reads and writes guest RAM, so it must be gone before that RAM is: hv_dt_fixup_join (machine
   teardown, and the next hv_dt_fixup_start) tells it to quit and waits. It checks between steps, and its naps end at
   once on the signal. */
static pthread_t scan_tid;
static int scan_running;
static _Atomic int quit;
static pthread_mutex_t nap_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t nap_cv = PTHREAD_COND_INITIALIZER;

/* Pages of anonymous RAM the host has never handed out read as zero, and reading one makes it real memory: scanning
   all of it made every page of the Mac's RAM the host's within two seconds of a boot (lab, 5 GB Mac: 5.3 GB footprint
   at 3 s, 1.1 GB without it at 25 s), and a pause had to save all of it. With untouched_zero, each pass first asks
   which pages have ever held anything (mincore: resident or paged out) and reads only those. */
static int untouched_zero;
static uint8_t *seen;       /* per host page, this pass: may hold data */
static uint64_t seen_pages;
void hv_dt_fixup_untouched_zero(int on) { untouched_zero = on; }

static void look_at_pages(void) {
    if (!untouched_zero) return;
    uint64_t n = (ram_size + HPAGE - 1) / HPAGE;
    if (seen_pages != n) {
        free(seen);
        seen = malloc(n);
        seen_pages = seen ? n : 0;
    }
    if (!seen || mincore(ram, ram_size, (char *)seen) != 0) {
        free(seen);
        seen = NULL, seen_pages = 0, untouched_zero = 0; /* read everything, as before */
        fprintf(stderr, "hengevm: device tree: cannot ask which RAM pages are in use; scanning all of it\n");
    }
}

static int has_data(uint64_t off) {
    return !untouched_zero || !seen || off >= ram_size || (seen[off / HPAGE] & (MINCORE_INCORE | MINCORE_PAGED_OUT));
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* A flattened device tree (v17 header), whole within avail. The guest keeps running while the host reads its RAM, so
   the header is read once: h gets the fields as they were checked, and the walk takes every bound from h, never from
   a second read the guest may have changed meanwhile. */
int hv_dtb_header(const uint8_t *b, uint64_t avail, HvDtbHeader *h) {
    if (avail < 40) return 0;
    uint32_t magic = be32(b), total = be32(b + 4), off_struct = be32(b + 8), off_strings = be32(b + 12);
    uint32_t version = be32(b + 20), size_strings = be32(b + 32), size_struct = be32(b + 36);
    if (magic != 0xd00dfeed || version < 16 || version > 18 || total < 40 || total > (1u << 20) || total > avail) return 0;
    if (!(off_struct < total && off_strings < total && size_struct <= total - off_struct &&
          size_strings <= total - off_strings)) return 0;
    if (h) *h = (HvDtbHeader){total, off_struct, off_strings, size_struct, size_strings};
    return 1;
}

static int is_dtb(const uint8_t *b, uint64_t avail) { return hv_dtb_header(b, avail, NULL); }

/* A shorter string is NUL-padded to the property's length: the tree is edited
   in place, and device-tree strings are read as C strings. The slot may be
   larger than the stock string (a fixed-size field), so only its prefix needs
   to match. Only the stock value is replaced, so another pass changes nothing,
   and a value iBoot put back is replaced again. */
/* /defaults/vmm-present is what the kernel reports as kern.hv_vmm_present. Core ML's engine (Espresso) reads it and,
   in a VM, runs every model on the CPU whatever compute units the app asked for ("VM detected: Forcing compute
   path"), although the paravirtual GPU runs the same convolutions about 7x faster than the emulated CPU. Clearing it
   lets Core ML pick the GPU. Not at boot: with it 0 from the start watchdogd crashes and the guest panics (24G90). The
   kernel answers the sysctl from this blob on every call (PE_get_default), so clearing it once launchd's boot-time
   decisions are made (watchdogd is simply not started in a VM) reaches every app started later. On by default, 60 s
   after the watch starts (an iPad cold boot draws its first screen by 21 s, a lab boot is settled by 30 s; launchd
   decides about watchdogd long before either); HV_HIDE_VMM=0 leaves the flag alone, HV_HIDE_VMM=N waits N seconds
   (at least 30). A 4-byte 1 becomes 0; nothing else changes. */
static int vmm(uint8_t *data, uint32_t len) {
    if (!vmm_now || len != 4 || le32(data) != 1) return 0;
    memset(data, 0, 4);
    return 1;
}

static int replace(uint8_t *data, uint32_t len, const char *stock, const char *want) {
    uint32_t sl = (uint32_t)strlen(stock), n = (uint32_t)strlen(want) + 1;
    if (n > len || len < sl || memcmp(data, stock, sl)) return 0;
    if (len > sl && data[sl] != 0) return 0; /* the stock string must end here */
    memcpy(data, want, n);
    memset(data + n, 0, len - n);
    return 1;
}

/* One mismatch is worth the whole story: the slot's real size and value say
   whether the firmware differs from what this expects. A value already rewritten
   is not a mismatch. */
static void mismatch(const char *prop, const uint8_t *data, uint32_t len, const char *stock, const char *want) {
    if (diag) return;
    uint32_t wl = (uint32_t)strlen(want) + 1;
    if (len >= wl && memcmp(data, want, wl) == 0) return;
    diag = 1;
    fprintf(stderr, "hengevm: device tree: %s is %u bytes \"%.*s\" (stock \"%s\", wanted \"%s\"); leaving it\n",
            prop, len, (int)(len < 60 ? len : 60), (const char *)data, stock, want);
}

/* HV_SIP=0xNN (lab): the Mac boots with that System Integrity Protection configuration. XNU's csr_bootstrap, one of
   the first things the kernel does, reads it from /chosen/asmb "lp-sip0" — a u64 whose low 32 bits are the
   csr_config bitfield (csr.h's CSR_ALLOW_*; 0 is as restrictive as the property being absent, which is what the
   firmware does when SIP is on). iBoot copies the lp-* properties from the booted volume's LocalPolicy, so on the
   virtual Mac lp-sip0 is absent and cannot simply be appended: the ADT is packed. lp-rpnh (the 48-byte
   remote-policy nonce hash, an anti-replay value the firmware checks and the kernel does not read) is the room:
   {"lp-sip0", 8, value} then {"henge-pad", 4, 0} fill its 84 bytes exactly, the node's property count goes up by
   one, and nothing after it moves. A property already there is updated in place. */
static int sip_want, sip_logged;
static uint64_t sip_value;

static uint64_t adt_skip(const uint8_t *p, uint64_t avail, int depth) {
    if (depth > 64 || avail < 8) return 0;
    uint32_t nprop = le32(p), nchild = le32(p + 4);
    if (nprop > 4096 || nchild > 4096) return 0;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return 0;
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return 0;
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild; i++) {
        if (off >= avail) return 0;
        uint64_t used = adt_skip(p + off, avail - off, depth + 1);
        if (!used) return 0;
        off += used;
    }
    return off;
}

/* The property named `name` in the node at p: offset of its header from p, or 0. */
static uint64_t adt_prop(const uint8_t *p, uint64_t avail, const char *name, uint32_t *size_out) {
    uint32_t nprop = le32(p);
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop && off + 36 <= avail; i++) {
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        if (!strncmp((const char *)(p + off), name, 32)) {
            if (size_out) *size_out = size;
            return off;
        }
        off += 36 + ((size + 3) & ~3u);
    }
    return 0;
}

/* The child of the node at p whose "name" property is `name`: offset from p, or 0. */
static uint64_t adt_child(const uint8_t *p, uint64_t avail, const char *name) {
    uint32_t nprop = le32(p), nchild = le32(p + 4);
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop && off + 36 <= avail; i++) off += 36 + (((le32(p + off + 32) & 0x7fffffff) + 3) & ~3u);
    for (uint32_t i = 0; i < nchild && off < avail; i++) {
        uint32_t sz;
        uint64_t np = adt_prop(p + off, avail - off, "name", &sz);
        if (np && sz == strlen(name) + 1 && !memcmp(p + off + np + 36, name, sz)) return off;
        uint64_t used = adt_skip(p + off, avail - off, 1);
        if (!used) return 0;
        off += used;
    }
    return 0;
}

static int adt_sip(uint8_t *root, uint64_t avail) {
    if (!sip_want) return 0;
    uint64_t c = adt_child(root, avail, "chosen");
    uint64_t a = c ? adt_child(root + c, avail - c, "asmb") : 0;
    if (!a) {
        if (!sip_logged++) fprintf(stderr, "hengevm: device tree: SIP: no /chosen/asmb to take an lp-sip0; leaving SIP as it is\n");
        return 0;
    }
    uint8_t *node = root + c + a;
    uint64_t navail = avail - c - a;
    uint32_t sz;
    uint64_t have = adt_prop(node, navail, "lp-sip0", &sz);
    if (have && sz != 8) {
        if (!sip_logged++) fprintf(stderr, "hengevm: device tree: SIP: lp-sip0 is %u bytes, not the u64 the kernel takes; leaving it\n", sz);
        return 0;
    }
    if (have) {
        uint64_t cur;
        memcpy(&cur, node + have + 36, 8);
        if (cur == sip_value) return 0;
        memcpy(node + have + 36, &sip_value, 8);
    } else {
        uint64_t slot = adt_prop(node, navail, "lp-rpnh", &sz);
        if (!slot || sz != 48) {
            if (!sip_logged++) fprintf(stderr, "hengevm: device tree: SIP: no 48-byte lp-rpnh in /chosen/asmb to take the place of; leaving SIP on\n");
            return 0;
        }
        uint8_t *s = node + slot;
        uint8_t pad[40] = {0}, sip[44] = {0};
        strcpy((char *)pad, "henge-pad");
        pad[32] = 4;
        strcpy((char *)sip, "lp-sip0");
        sip[32] = 8;
        memcpy(sip + 36, &sip_value, 8);
        memcpy(s + 44, pad, sizeof pad); /* the tail first: until the count goes up, nothing reads past lp-sip0's 8 bytes */
        memcpy(s, sip, sizeof sip);
        uint32_t n = le32(node) + 1;
        memcpy(node, &n, 4);
    }
    fprintf(stderr, "hengevm: device tree: SIP configuration %#llx written to /chosen/asmb lp-sip0 after %.2f s\n",
            (unsigned long long)sip_value, now() - started);
    return 1;
}

/* Apple's ADT (m1n1 proxyclient/m1n1/adt.py): no magic. A node is {u32 prop_count,
   u32 child_count, prop_count properties, child_count child nodes}; a property is
   {char name[32], u32 size, u8 value[size & 0x7fffffff]}, each property 4-aligned.
   Patch identity properties by name and stock value — "model" by name leaves the
   "compatible" array (driver matching) alone. Returns bytes consumed, 0 on error. */
static uint64_t adt_walk(uint8_t *p, uint64_t avail, int depth, int *changed) {
    if (depth > 64 || avail < 8) return 0;
    uint32_t nprop = le32(p), nchild = le32(p + 4);
    if (nprop > 4096 || nchild > 4096) return 0;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return 0;
        const char *name = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return 0;
        if (memchr(name, 0, 32)) {
            if (want_model[0] && !strcmp(name, "model"))
                *changed += replace(p + off, size, STOCK_MODEL, want_model);
            else if (want_name[0] && !strcmp(name, "product-name"))
                *changed += replace(p + off, size, STOCK_NAME, want_name);
            else if (!strcmp(name, "vmm-present"))
                *changed += vmm(p + off, size);
        }
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild; i++) {
        if (off >= avail) return 0;
        uint64_t used = adt_walk(p + off, avail - off, depth + 1, changed);
        if (!used) return 0;
        off += used;
    }
    return off;
}

/* Every read and write stays inside h's struct and strings blocks, whatever the guest writes meanwhile. Names are
   compared with bounded memcmp, not strcmp: a NUL seen a moment ago may be gone at the next read. */
int hv_dt_fixup_walk(uint8_t *b, const HvDtbHeader *h) {
    const uint32_t size_strings = h->size_strings;
    const uint8_t *strings = b + h->off_strings, *stop = b + h->off_struct + h->size_struct;
    const uint8_t *p = b + h->off_struct;
    int depth = 0, in_product = 0, changed = 0;
    while (p + 4 <= stop) {
        uint32_t tok = be32(p);
        p += 4;
        if (tok == 9) break;    /* FDT_END */
        if (tok == 4) continue; /* FDT_NOP */
        if (tok == 1) {         /* FDT_BEGIN_NODE: name, NUL-terminated, padded to 4 */
            const uint8_t *name = p;
            while (p < stop && *p) p++;
            if (p >= stop) break;
            size_t nlen = (size_t)(p - name); /* bytes before the NUL this pass saw */
            p++;
            p += (4 - ((uintptr_t)p & 3)) & 3;
            if (p > stop) break;
            depth++;
            if (depth == 2) in_product = nlen == 7 && !memcmp(name, "product", 7);
            continue;
        }
        if (tok == 2) { /* FDT_END_NODE */
            if (depth == 2) in_product = 0;
            depth--;
            continue;
        }
        if (tok != 3 || p + 8 > stop) break; /* FDT_PROP: {len, nameoff, data} */
        uint32_t len = be32(p), nameoff = be32(p + 4);
        p += 8;
        if (len > (uint64_t)(stop - p) || nameoff >= size_strings) break;
        uint8_t *data = (uint8_t *)p;
        p += (len + 3) & ~3u;
        if (p > stop) break;
        const uint8_t *pname = strings + nameoff;
        uint32_t room = size_strings - nameoff; /* bytes of the strings block from pname on */
#define NAMED(lit) (room >= sizeof lit && !memcmp(pname, lit, sizeof lit)) /* the NUL included */
        if (depth == 1 && want_model[0] && NAMED("model")) {
            int r = replace(data, len, STOCK_MODEL, want_model);
            if (r) changed += r;
            else mismatch("model", data, len, STOCK_MODEL, want_model);
        } else if (depth == 2 && in_product && want_name[0] && NAMED("product-name")) {
            int r = replace(data, len, STOCK_NAME, want_name);
            if (r) changed += r;
            else mismatch("product-name", data, len, STOCK_NAME, want_name);
        } else if (NAMED("vmm-present")) {
            changed += vmm(data, len);
        }
#undef NAMED
    }
    return changed;
}

int hv_dt_fixup_blob(uint8_t *b, uint64_t avail) {
    HvDtbHeader h;
    if (!hv_dtb_header(b, avail, &h)) return 0;
    return hv_dt_fixup_walk(b, &h);
}

int hv_dt_fixup_start(uint8_t *r, uint64_t size, uint64_t base, const char *product_name, const char *model_id) {
    hv_dt_fixup_join(); /* an earlier machine's scan, if any, is gone before its state is reset */
    ram = r;
    ram_size = size;
    ram_base = base;
    want_name[0] = want_model[0] = 0;
    active = total_changed = ntracked = have_final = final_adt = diag = 0;
    final_off = final_len = 0;
    passes = magic_seen = magic_valid = string_hits = 0;
    magic_logged = ba_logged = 0;
    started = last_pass = 0;
    if (!r) return 0;
    if (product_name && *product_name) {
        if (strlen(product_name) > strlen(STOCK_NAME))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the name slot; leaving it\n", product_name);
        else snprintf(want_name, sizeof want_name, "%s", product_name);
    }
    if (model_id && *model_id) {
        if (strlen(model_id) > strlen(STOCK_MODEL))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the model slot; leaving it\n", model_id);
        else snprintf(want_model, sizeof want_model, "%s", model_id);
    }
    const char *hv = getenv("HV_HIDE_VMM");
    hide_vmm = !hv ? 60 : atoi(hv) <= 0 ? 0 : atoi(hv) < 30 ? 60 : atoi(hv);
    vmm_now = 0;
    const char *sv = getenv("HV_SIP");
    sip_want = sv && *sv;
    sip_value = sip_want ? strtoull(sv, NULL, 0) : 0;
    sip_logged = 0;
    active = want_name[0] || want_model[0] || hide_vmm || sip_want;
    if (active) {
        started = now();
        fprintf(stderr, "hengevm: device tree: watching for the guest's tree (name \"%s\", model \"%s\"%s)\n",
                want_name[0] ? want_name : "-", want_model[0] ? want_model : "-", hide_vmm ? ", vmm-present cleared later" : "");
    }
    return active;
}

/* Rewrite the held final tree in its own format. */
static int patch_final(void) {
    if (final_adt) {
        int ch = 0;
        if (!adt_walk(ram + final_off, final_len, 0, &ch)) return 0; /* the guest left it malformed just now; the next poll retries */
        adt_sip(ram + final_off, final_len); /* logs its own write; SIP is not one of the string counts */
        return ch;
    }
    return hv_dt_fixup_blob(ram + final_off, final_len);
}

int hv_dt_fixup_tree(uint64_t offset, uint64_t len) {
    if (!active || have_final) return have_final;
    if (offset + 40 > ram_size || len < 40 || len > (1u << 20) || offset + len > ram_size) return 0;
    uint8_t *b = ram + offset;
    int adt = 0, n = 0;
    if (is_dtb(b, len)) {
        n = hv_dt_fixup_blob(b, len);
    } else {
        int ch = 0;
        if (!adt_walk(b, len, 0, &ch)) return 0; /* neither an FDT blob nor an ADT */
        adt = 1;
        adt_sip(b, len); /* logs its own write; SIP is not one of the string counts */
        n = ch;
    }
    have_final = 1;
    final_off = offset;
    final_len = len;
    final_adt = adt;
    fprintf(stderr, "hengevm: device tree: holding the final tree at RAM +%llx (%llu bytes, %s)\n",
            (unsigned long long)offset, (unsigned long long)len, adt ? "Apple ADT" : "FDT");
    if (n) {
        fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s\n",
                (unsigned long long)offset, n, n == 1 ? "" : "s");
        total_changed += n;
    }
    return 1;
}

/* Patch a tree found by the scan, remembering it so a value iBoot puts back is
   replaced again. */
static void consider(uint64_t off, uint64_t avail) {
    if (!is_dtb(ram + off, avail)) return;
    int known = 0;
    for (int i = 0; i < ntracked; i++) known |= tracked[i] == off;
    if (!known && ntracked < 8) tracked[ntracked++] = off;
    int n = hv_dt_fixup_blob(ram + off, avail);
    if (n) {
        fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d identity string%s\n",
                (unsigned long long)off, n, n == 1 ? "" : "s");
        total_changed += n;
    }
}

/* boot_args names the final tree's exact address: DeviceTreeP at +96 (q[12]),
   length at +104 (q[13]); try +88 (q[11]) too in case this revision has no
   machineType. DeviceTreeP is a kASLR-slid VIRTUAL address (0xfffffe…): physical
   is vaddr - virt_base + phys_base, as m1n1's boot protocol documents. The magic
   check decides which candidate is right. */
static uint64_t dt_phys(uint64_t v, uint64_t virt_base, uint64_t phys_base) {
    if (v >> 40 == 0xfffffe && virt_base) return v - virt_base + phys_base;
    return v; /* already physical */
}

/* A quick gate before the full parse: an FDT magic, or an ADT root with sane
   nonzero counts. Keeps the walker off obvious garbage. */
static int looks_like_tree(const uint8_t *b, uint64_t avail) {
    if (avail < 40) return 0;
    if (be32(b) == 0xd00dfeed) return 1;
    uint32_t nprop = le32(b), nchild = le32(b + 4);
    return nprop > 0 && nprop <= 4096 && nchild <= 4096;
}

static void find_boot_args_tree(void) {
    if (have_final) return;
    for (uint64_t off = 0; off + 0x1000 <= ram_size && active; off += 0x4000) {
        if (!has_data(off)) continue;
        const uint64_t *q = (const uint64_t *)(ram + off);
        const uint16_t *h = (const uint16_t *)(ram + off);
        if (h[0] < 2 || h[0] > 3 || h[1] < 1 || h[1] > 3) continue; /* revision, version */
        if (q[1] >> 40 != 0xfffffe || q[2] < ram_base || q[2] >= ram_base + ram_size || q[3] == 0 || q[3] > ram_size)
            continue;
        if (ba_logged < 3) {
            ba_logged++;
            uint64_t pa = dt_phys(q[12], q[1], q[2]);
            fprintf(stderr, "hengevm: device tree: boot_args at RAM +%llx: virt_base=%llx phys_base=%llx devtree=%llx -> phys %llx, len %u\n",
                    (unsigned long long)off, (unsigned long long)q[1], (unsigned long long)q[2],
                    (unsigned long long)q[12], (unsigned long long)pa, (uint32_t)q[13]);
            if (pa >= ram_base && pa - ram_base + 16 <= ram_size) {
                const uint8_t *d = ram + (pa - ram_base);
                fprintf(stderr, "hengevm: device tree:   bytes at the tree: %02x %02x %02x %02x %02x %02x %02x %02x\n",
                        d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
            }
        }
        const uint64_t cand[2] = {q[12], q[11]};
        const uint32_t clen[2] = {(uint32_t)q[13], (uint32_t)q[12]};
        for (int c = 0; c < 2; c++) {
            uint64_t dt_pa = dt_phys(cand[c], q[1], q[2]);
            uint32_t dt_len = clen[c];
            if (dt_pa < ram_base || dt_pa - ram_base + 40 > ram_size || dt_len < 40 || dt_len > (1u << 20) ||
                dt_pa - ram_base + dt_len > ram_size) continue;
            uint64_t dt_off = dt_pa - ram_base;
            if (looks_like_tree(ram + dt_off, dt_len) && hv_dt_fixup_tree(dt_off, dt_len)) return;
        }
    }
}

/* The surest anchor: the product-name string the kernel displays. boot_args may
   point at a wrapped tree, and the magic may sit at any alignment, so find the
   string itself, then the tree header before it. If the tree parses, both strings
   are rewritten through it; if its format is opaque, the display string is patched
   in place (safe for product-name; the model identifier is left to a real tree). */
static void patch_name_in_place(uint64_t off) {
    uint32_t sl = (uint32_t)strlen(STOCK_NAME) + 1, n = (uint32_t)strlen(want_name) + 1;
    if (!want_name[0] || n > sl || memcmp(ram + off, STOCK_NAME, sl)) return;
    memcpy(ram + off, want_name, n);
    memset(ram + off + n, 0, sl - n);
    total_changed++;
    fprintf(stderr, "hengevm: device tree: patched product-name in place at RAM +%llx\n", (unsigned long long)off);
}

static void find_by_string(void) {
    if (have_final) return;
    size_t nlen = strlen(STOCK_NAME) + 1; /* the property value, NUL included */
    uint64_t pos = 0;
    int hits = 0;
    while (pos + nlen <= ram_size && active) {
        /* The next run of pages that may hold data. */
        while (pos < ram_size && !has_data(pos)) pos = (pos & ~(HPAGE - 1)) + HPAGE;
        uint64_t end = pos;
        while (end < ram_size && has_data(end)) end = (end & ~(HPAGE - 1)) + HPAGE;
        if (end > ram_size) end = ram_size;
        if (pos + nlen > end) {
            pos = end;
            continue;
        }
        const uint8_t *hit = memmem(ram + pos, end - pos, STOCK_NAME, nlen);
        if (!hit) {
            pos = end;
            continue;
        }
        uint64_t hoff = (uint64_t)(hit - ram);
        string_hits++;
        if (hits < 3)
            fprintf(stderr, "hengevm: device tree: product-name string at RAM +%llx\n", (unsigned long long)hoff);
        hits++;
        /* The tree's magic precedes the string; walk back to the nearest valid
           header whose span reaches the string. */
        uint64_t floor = hoff > (1u << 20) ? hoff - (1u << 20) : 0;
        int found = 0;
        for (uint64_t b = hoff & ~3ull; b > floor; b -= 4) {
            if (!has_data(b)) {
                b &= ~(HPAGE - 1); /* the loop steps back into the page before */
                continue;
            }
            const uint8_t *c = ram + b;
            if (c[0] != 0xd0 || c[1] != 0x0d || c[2] != 0xfe || c[3] != 0xed) continue;
            if (!is_dtb(c, ram_size - b) || b + be32(c + 4) <= hoff) continue;
            fprintf(stderr, "hengevm: device tree: the string sits in a tree at RAM +%llx (%u bytes)\n",
                    (unsigned long long)b, be32(c + 4));
            hv_dt_fixup_tree(b, be32(c + 4));
            found = 1;
            break;
        }
        if (found) return;
        if (hits <= 3)
            fprintf(stderr, "hengevm: device tree: no tree magic before the string at +%llx; patching the string\n",
                    (unsigned long long)hoff);
        patch_name_in_place(hoff);
        pos = hoff + nlen;
    }
}

/* One scan pass. Runs on the background thread (or, in tests, inline). */
static void scan_pass(void) {
    passes++;
    look_at_pages();
    /* Trees already found may have had a value put back. */
    for (int i = 0; i < ntracked; i++) {
        if (tracked[i] + 40 > ram_size || !is_dtb(ram + tracked[i], ram_size - tracked[i])) continue;
        int n = hv_dt_fixup_blob(ram + tracked[i], ram_size - tracked[i]);
        if (n) {
            fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d string%s again\n",
                    (unsigned long long)tracked[i], n, n == 1 ? "" : "s");
            total_changed += n;
        }
    }
    /* Page-aligned trees anywhere in RAM: iBoot may load the tree high. */
    for (uint64_t off = 0; off + 40 <= ram_size && active; off += 0x1000) {
        if (!has_data(off)) {
            off = (off & ~(HPAGE - 1)) + HPAGE - 0x1000;
            continue;
        }
        const uint8_t *b = ram + off;
        if (b[0] != 0xd0 || b[1] != 0x0d || b[2] != 0xfe || b[3] != 0xed) continue;
        magic_seen++;
        if (!is_dtb(b, ram_size - off)) {
            if (magic_logged < 5) {
                magic_logged++;
                fprintf(stderr, "hengevm: device tree: magic at RAM +%llx, header rejected (ver %u, total %u, struct@%u, strings@%u)\n",
                        (unsigned long long)off, be32(b + 20), be32(b + 4), be32(b + 8), be32(b + 12));
            }
            continue;
        }
        magic_valid++;
        consider(off, ram_size - off);
    }
    /* Finer: iBoot's heap allocations are 16-byte aligned, not always page-aligned. */
    uint64_t limit = ram_size < SCAN_WINDOW ? ram_size : SCAN_WINDOW;
    for (uint64_t off = 0; off + 40 <= limit; off += 16) {
        if (!(off & 0xffff) && !active) return;
        if (!(off & (HPAGE - 1)) && !has_data(off)) {
            off += HPAGE - 16;
            continue;
        }
        const uint8_t *b = ram + off;
        if (b[0] == 0xd0 && b[1] == 0x0d && b[2] == 0xfe && b[3] == 0xed) consider(off, limit - off);
    }
    if (active) find_boot_args_tree();
    if (active) find_by_string();
}

/* HV_HIDE_VMM: once boot is far enough along (the GPU drew, or the watch gave up), clear vmm-present. */
void hv_dt_fixup_clear_vmm(void) {
    if (!hide_vmm || vmm_now) return;
    vmm_now = 1;
    int n = have_final ? patch_final() : 0;
    if (n) fprintf(stderr, "hengevm: device tree: vmm-present cleared after %.0f s (kern.hv_vmm_present 0: Core ML may use the GPU)\n", now() - started);
    else fprintf(stderr, "hengevm: device tree: vmm-present: %s\n", have_final ? "not 1 in the boot tree; left as it is"
                                                                              : "no boot tree held (a resumed Mac keeps what it had)");
    total_changed += n;
}

void hv_dt_fixup_poll(void) {
    if (!active) return;
    double t = now();
    if (t - started > GIVE_UP) {
        fprintf(stderr, "hengevm: device tree: giving up after %.0f s (%d rewritten)\n", GIVE_UP, total_changed);
        active = 0;
        return;
    }
    /* The final tree, once boot_args has named it: re-patch at once, no throttle. */
    if (have_final) {
        int n = patch_final();
        if (n) {
            fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s\n",
                    (unsigned long long)final_off, n, n == 1 ? "" : "s");
            total_changed += n;
        }
        return;
    }
    if (t - last_pass < SCAN_EVERY) return;
    last_pass = t;
    scan_pass();
}

/* Sleeps us microseconds, or until hv_dt_fixup_join asks the thread to quit. */
static void nap(unsigned us) {
    struct timespec rel = {.tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000};
    pthread_mutex_lock(&nap_mu);
    if (!quit) pthread_cond_timedwait_relative_np(&nap_cv, &nap_mu, &rel);
    pthread_mutex_unlock(&nap_mu);
}

static void *scan_thread(void *arg) {
    (void)arg;
    while (!quit && (active || (hide_vmm && !vmm_now))) {
        if (active) hv_dt_fixup_poll();
        if (!quit && hide_vmm && !vmm_now && now() - started >= hide_vmm) hv_dt_fixup_clear_vmm();
        nap(active ? 1000 : 250000);
    }
    return NULL;
}

void hv_dt_fixup_run(void) {
    if (scan_running) return;
    quit = 0;
    if (pthread_create(&scan_tid, NULL, scan_thread, NULL) == 0) scan_running = 1;
}

void hv_dt_fixup_stop(void) {
    if (!active) return;
    fprintf(stderr, "hengevm: device tree: the GPU drew after %llu passes (%llu tree magic seen, %llu valid, %llu name strings); %d string%s rewritten%s\n",
            (unsigned long long)passes, (unsigned long long)magic_seen, (unsigned long long)magic_valid,
            (unsigned long long)string_hits, total_changed, total_changed == 1 ? "" : "s",
            total_changed ? "" : ", the guest keeps its own name");
    active = 0;
}

void hv_dt_fixup_join(void) {
    active = 0; /* quietly: the scan loops check it, so the thread leaves within a step */
    pthread_mutex_lock(&nap_mu);
    quit = 1;
    pthread_cond_broadcast(&nap_cv);
    pthread_mutex_unlock(&nap_mu);
    if (!scan_running) return;
    if (!pthread_equal(scan_tid, pthread_self())) pthread_join(scan_tid, NULL);
    scan_running = 0;
}
