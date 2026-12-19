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
static int hide_vmm, vmm_now; /* minimum delay and whether the deferred Core ML change ran */
static _Atomic int gpu_drew; /* only a real guest GPU frame qualifies this boot */
static _Atomic int active; /* the scan thread reads it; stop() clears it from the guest thread */
static int total_changed, diag;
static double started, last_pass, paused_at;
static uint64_t tracked[8];
static int ntracked;
static uint64_t final_off, final_len; /* the tree boot_args names, once known */
static int have_final, final_adt; /* final_adt: Apple's magic-less ADT, not an FDT blob */
/* The Mac identity (hv_dt_fixup_set_identity; upstream's iDream port), taken by start() and cleared there, so it
   applies to the machine it was set for and no other. id_active is 0 for every Mac that has not chosen an identity,
   and then nothing below writes more than it did before the port. */
static HvPlatformId id_pending, identity;
static int id_ready, id_active, identity_logged;
/* With an identity the model and product name may already be real values (an earlier boot's, or a profile's), not
   the firmware's stock strings; they are replaced by name only in this machine's own tree: the one boot_args names,
   or one found by its serial-number or stock product name. A tree found only by its magic keeps its own. */
static int patch_real;
/* A tree boot_args names sits in a buffer whose size the firmware published, so a value too long for its slot (iBoot's
   eight-byte serial-number) can grow in place. These say which buffer a patch may grow, and by how much. */
static uint8_t *grow_root;
static uint64_t grow_span, grow_room;
static uint64_t final_span;         /* the held ADT's walked size, after any growth */
static uint64_t final_pub_len;      /* DeviceTreeLength as boot_args publishes it */
static uint64_t final_len_off;      /* RAM offset of that u32, when boot_args named the tree */
static int have_final_len_off;
/* ADTs found by the identity's scan anchors (not boot_args): iBoot writes its placeholders into them when it
   finalises, after an early patch, so they are re-patched every pass. */
static uint64_t tracked_adt[8], tracked_adt_span[8];
static int ntracked_adt;
static double property_scan_at; /* find_by_property's throttle */
/* Guest sleep needs /defaults/sleep-disabled cleared, so the tree is always watched for it (sleep_disabled).
   HV_NO_SLEEP_DT=1 is for the tree-fixup tests that check what happens with nothing configured. */
static int sleep_want = 1;
static uint64_t passes, magic_seen, magic_valid, string_hits; /* what the scan saw, for the stop summary */
static int magic_logged, ba_logged;
/* The scan thread reads and writes guest RAM, so it must be gone before that RAM is: hv_dt_fixup_join (machine
   teardown, and the next hv_dt_fixup_start) tells it to quit and waits. It checks between steps, and its naps end at
   once on the signal. */
static pthread_t scan_tid;
static int scan_running;
static _Atomic int quit;
static pthread_mutex_t nap_mu = PTHREAD_MUTEX_INITIALIZER;
/* The scan thread and CPU 0's handoff hook both read and write the scan's state (have_final, the slots, the tree). */
static pthread_mutex_t fixup_mu = PTHREAD_MUTEX_INITIALIZER;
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
   decisions are made (watchdogd is simply not started in a VM) reaches every app started later. A slow disk can
   leave launchd in early startup even after 60 seconds. Require the guest's first GPU frame as well as the delay.
   If the scan times out or ends in sleep before a frame, keep the boot value. HV_HIDE_VMM=0 leaves it alone.
   HV_HIDE_VMM=N sets the minimum delay in seconds (at least 30, default 60). */
static int vmm(uint8_t *data, uint32_t len) {
    if (!vmm_now || len != 4 || le32(data) != 1) return 0;
    memset(data, 0, 4);
    return 1;
}

/* /defaults/sleep-disabled: iBoot sets it in the virtual Mac's device tree, and IOPMrootDomain reads it into
   gSleepDisabledFlag and then refuses system sleep with 0xe00002e2. The test_sleep_in_vm boot-arg clears that flag
   but makes ml_arm_sleep skip the PSCI SYSTEM_SUSPEND call ("just jump straight to the CPU resume point"), so the
   guest never really suspends. Clear the property instead: gSleepDisabledFlag stays 0 and the real PSCI path runs. */
static int sleep_disabled(uint8_t *data, uint32_t len) {
    static int logged;
    if (len < 1 || len > 4) return 0;
    int dirty = 0;
    for (uint32_t i = 0; i < len; i++) dirty |= data[i] != 0;
    if (!dirty) return 0;
    memset(data, 0, len);
    if (!logged++) fprintf(stderr, "hengevm: device tree: /defaults/sleep-disabled cleared (%u bytes); guest sleep is enabled\n", len);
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

/* ---- the Mac identity (only with id_active) ----

   The serial properties, by name, replaced whatever the firmware left there when the slot has room. iBoot's tree
   does not always hold a string: its serial-number can be an eight-character prefix and then bytes it never set,
   which a guest prints as the serial followed by symbols. A slot too short for the value grows when the buffer's
   size is known (grow_root), else a string that fits is written (may_truncate) or the slot is left. */
static int replace_identity(uint8_t *data, uint32_t len, const char *prop, const char *want, uint32_t *grown,
                            int may_truncate) {
    uint32_t wl = (uint32_t)strlen(want) + 1;
    if (len < wl) {
        uint32_t oldpad = (len + 3) & ~3u, newpad = (wl + 3) & ~3u;
        uint64_t delta = (uint64_t)newpad - oldpad;
        uint64_t at = grow_root ? (uint64_t)(data - grow_root) : 0;
        if (!grow_root || at + oldpad > grow_span || grow_span + delta > grow_room || delta > 64) {
            if (may_truncate && len >= 2) {
                uint32_t take = len - 1;
                if (memcmp(data, want, take) == 0 && data[take] == 0) return 0; /* already written */
                memcpy(data, want, take);
                data[take] = 0;
                if (!diag) {
                    diag = 1;
                    fprintf(stderr, "hengevm: device tree: %s is %u bytes, too short for \"%s\"; wrote \"%.*s\"\n",
                            prop, len, want, (int)take, want);
                }
                return 1;
            }
            if (!diag) {
                diag = 1;
                fprintf(stderr, "hengevm: device tree: %s is %u bytes, too short for \"%s\"; leaving it\n", prop, len, want);
            }
            return 0;
        }
        memmove(grow_root + at + newpad, grow_root + at + oldpad, grow_span - (at + oldpad));
        const uint8_t size_le[4] = {(uint8_t)wl, (uint8_t)(wl >> 8), (uint8_t)(wl >> 16), (uint8_t)(wl >> 24)};
        memcpy(data - 4, size_le, 4); /* the property's size field, just before its value */
        memcpy(data, want, wl);
        memset(data + wl, 0, newpad - wl);
        grow_span += delta;
        if (!diag) {
            diag = 1;
            fprintf(stderr, "hengevm: device tree: %s is %u bytes, too short for \"%s\"; grew it to %u\n", prop, len, want, wl);
        }
        if (grown) *grown = wl;
        return 1;
    }
    if (memcmp(data, want, wl) == 0) return 0; /* already this machine's */
    memcpy(data, want, wl);
    memset(data + wl, 0, len - wl);
    return 1;
}

enum { ID_SERIAL, ID_MLB, ID_MODEL_NUMBER, ID_SYSTEM_ID };

/* The identity properties in one place: the ADT walk and the FDT walk both use it. */
static int identity_prop(int which, uint8_t *data, uint32_t len, uint32_t *grown) {
    switch (which) {
    case ID_SERIAL: return replace_identity(data, len, "serial-number", identity.serial, grown, 1);
    case ID_MLB: return replace_identity(data, len, "mlb-serial-number", identity.mlb, grown, 1);
    case ID_MODEL_NUMBER: /* System Information's part number; the firmware may leave a syscfg reference there */
        return identity.model_number[0] ? replace_identity(data, len, "model-number", identity.model_number, grown, 0) : 0;
    case ID_SYSTEM_ID: /* IOPlatformUUID: sixteen raw bytes, as the firmware writes it */
        if (len != 16 || !memcmp(data, identity.uuid, 16)) return 0;
        memcpy(data, identity.uuid, 16);
        return 1;
    }
    return 0;
}

/* The board each model identifier ships as. Anything else is taken for the 14-inch MacBook Pro (Mac17,13). */
static const char *board_of(const char *model) {
    static const struct { const char *model, *board; } boards[] = {
        {"Mac17,3", "J713sAP"}, {"Mac17,4", "J715sAP"}, {"Mac17,5", "J714cAP"},
        {"Mac13,1", "J375cAP"}, {"Macmini9,1", "J274AP"}, {"iMac21,1", "J456AP"},
    };
    for (size_t i = 0; i < sizeof boards / sizeof boards[0]; i++)
        if (!strcmp(boards[i].model, model)) return boards[i].board;
    return "J714sAP";
}

/* The board in upper case (target-sub-type, tagt, unique-model) or lower (tatp). */
static void board_case(const char *model, char *out, size_t n, int upper) {
    const char *board = board_of(model);
    size_t i = 0;
    for (; board[i] && i + 1 < n; i++) {
        char c = board[i];
        out[i] = upper ? (c >= 'a' && c <= 'z' ? (char)(c - 32) : c) : (c >= 'A' && c <= 'Z' ? (char)(c + 32) : c);
    }
    out[i] = 0;
}

/* The root's compatible list starts "VMA2MACOSAP\0VirtualMac2,1\0": the board and model take their place and the
   rest of the list moves up, the property keeping its size. Only that stock prefix is replaced. */
static int replace_compatible(uint8_t *data, uint32_t len, const char *model) {
    static const char stock_prefix[] = "VMA2MACOSAP\0VirtualMac2,1";
    const uint32_t stock_len = sizeof stock_prefix;
    if (len < stock_len || memcmp(data, stock_prefix, stock_len) != 0) return 0;
    const char *board = board_of(model);
    uint32_t blen = (uint32_t)strlen(board) + 1, mlen = (uint32_t)strlen(model) + 1;
    if (blen + mlen > stock_len) return 0;
    uint32_t tail_len = len - stock_len;
    memmove(data + blen + mlen, data + stock_len, tail_len);
    memcpy(data, board, blen);
    memcpy(data + blen, model, mlen);
    memset(data + blen + mlen + tail_len, 0, stock_len - (blen + mlen));
    return 1;
}

/* HV_SIP_DT=1 (lab, on top of HV_SIP=0xNN): the Mac boots with that System Integrity Protection configuration.
   XNU's csr_bootstrap, one of the first things the kernel does, reads it from /chosen/asmb "lp-sip0" — a u64 whose
   low 32 bits are the csr_config bitfield (csr.h's CSR_ALLOW_*; 0 is as restrictive as the property being absent,
   which is what the firmware does when SIP is on). iBoot copies the lp-* properties from the booted volume's
   LocalPolicy, so on the virtual Mac lp-sip0 is absent, and iBoot's own last pass over the tree re-emits asmb with
   each property's name and value from the live tree but its size from iBoot's model (lab, 2026-12-10): a slot whose
   size we change comes back at its model size, and a 48-byte lp-sip0 is not the u64 the kernel takes. So the write
   takes over lp-stng, a u64 in the model: the name changes, the size does not, and the re-emission keeps it. An
   lp-sip0 already present is updated in place. */
static int sip_want, sip_logged;
static int sip_dump_wanted, sip_dumped; /* HV_SIP_DUMP: one asmb dump once the final tree is held (lab) */
static uint64_t sip_value;
static const char sip0name[32] = "lp-sip0"; /* the 32-byte name field, NUL-padded */
static const char sip1name[32] = "lp-sip1";
static uint64_t sip_slot_off; /* where lp-rpnh's header was, for the lab dump (absolute RAM offset) */
static uint64_t ba_off;       /* where boot_args was found: its DeviceTreeP is re-read every poll */
static int ba_known;
static _Atomic uint64_t display_hint = UINT64_MAX;

uint64_t hv_dt_fixup_boot_offset(void) { return atomic_load(&display_hint); }
/* Slots (lp-rpnh/lp-sip0 property headers) found in RAM by their names. The kernel may read its tree before
   boot_args can be seen (the handoff precedes the scan by more than XNU's startup takes), so the write cannot
   wait for that: the slot is enforced in place, in every copy, from the first scan pass on. */
static uint64_t sip_slots[8];
static int nsip_slots;
static void sip_slot_remember(uint64_t off);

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
    int changed = 0;
    /* The property the kernel reads has to survive iBoot's own last pass over the tree. That pass re-emits
       asmb with each property's name and value from the live tree but its size from iBoot's model (lab,
       2026-12-10): a slot we resize comes back at its model size, and a 48-byte lp-sip0 is not the u64
       csr_bootstrap takes. So the write takes over lp-stng — a u64 in the model — instead: the name changes,
       the size does not, and the re-emission keeps it. An lp-sip0 already present is updated in place. */
    uint32_t sz = 0;
    uint64_t take = adt_prop(node, navail, "lp-sip0", &sz);
    if (take && sz != 8) {
        if (!sip_logged++) fprintf(stderr, "hengevm: device tree: SIP: lp-sip0 is %u bytes, not the u64 the kernel takes; leaving it\n", sz);
        return changed; /* a malformed lp-sip0 is not a reason to take over lp-stng */
    }
    if (!take) {
        take = adt_prop(node, navail, "lp-stng", &sz);
        if (!take || sz != 8) {
            if (!sip_logged++) fprintf(stderr, "hengevm: device tree: SIP: no 8-byte lp-stng in /chosen/asmb to carry an lp-sip0; leaving SIP on\n");
            take = 0;
        }
    }
    if (take) {
        uint8_t *s = node + take;
        uint64_t cur = 0;
        memcpy(&cur, s + 36, 8);
        if (strncmp((const char *)s, "lp-sip0", 32) || cur != sip_value) {
            memcpy(s, sip0name, sizeof sip0name);
            memcpy(s + 36, &sip_value, 8);
            sip_slot_off = (uint64_t)(s - ram);
            sip_slot_remember(sip_slot_off);
            fprintf(stderr, "hengevm: device tree: SIP configuration %#llx written to /chosen/asmb lp-sip0 after %.2f s\n",
                    (unsigned long long)sip_value, now() - started);
            changed = 1;
        }
    }
    if (!take) return changed; /* no lp-sip0 slot: leave the rest of asmb alone too */
    /* csr_bootstrap synthesizes CSR_ALLOW_UNAUTHENTICATED_ROOT (0x800) from asmb "lp-sip1", a u32 bool, not from
       lp-sip0 (bsd/kern/kern_csr.c): without it the kernel clears 0x800 even when lp-sip0 has it. Set the model's
       property in place; the size matches the kernel's. */
    uint32_t s1sz = 0;
    uint64_t s1 = adt_prop(node, navail, "lp-sip1", &s1sz);
    int want1 = (sip_value & 0x800) != 0;
    if (!s1 && want1) {
        /* The virtual Mac's asmb has no lp-sip1 at all (sipdump, lab 2026-12-11: name, AAPL,phandle,
           lp-nsih, lp-spih, lp-sip0, lp-lpnh, lp-rpnh, lp-hrlp). csr_bootstrap takes the u32 bool from it,
           so 0x800 is cleared without one. Take over the 4-byte AAPL,phandle in asmb: the name and value
           change, the size stays iBoot's model size (4), and its re-emission keeps it. Nothing in /chosen/asmb
           is referenced by phandle. */
        uint32_t phsz = 0;
        uint64_t ph = adt_prop(node, navail, "AAPL,phandle", &phsz);
        if (ph && phsz == 4) {
            memcpy(node + ph, sip1name, sizeof sip1name);
            uint32_t one = 1;
            memcpy(node + ph + 36, &one, 4);
            s1 = ph, s1sz = 4;
            fprintf(stderr, "hengevm: device tree: SIP: asmb has no lp-sip1; took over AAPL,phandle for it (allows un- authenticated root) after %.2f s\n", now() - started);
            changed = 1;
        }
    }
    if (s1 && s1sz == 4) {
        uint32_t cur = 0;
        memcpy(&cur, node + s1 + 36, 4);
        if ((cur != 0) != want1) {
            uint32_t v = want1 ? 1 : 0;
            memcpy(node + s1 + 36, &v, 4);
            fprintf(stderr, "hengevm: device tree: SIP: /chosen/asmb lp-sip1 = %u (%s authenticated root) after %.2f s\n",
                    v, want1 ? "allows un-" : "keeps", now() - started);
            changed = 1;
        }
    } else if (s1 && s1sz != 4) {
        if (!sip_logged++) fprintf(stderr, "hengevm: device tree: SIP: lp-sip1 is %u bytes, not the u32 bool the kernel takes; leaving it\n", s1sz);
    }
    return changed;
}

/* ---- boot args (HV_BOOTARGS, lab) ----

   The kernel reads its command line from boot_args.CommandLine, 108 bytes into the structure iBoot builds
   (Revision, Version, virtBase, physBase, memSize, topOfKernelData, Boot_Video[6 x u64], machineType, pad,
   DeviceTreeP, DeviceTreeLength: XNU's pexpert/pexpert/arm64/boot.h). iBoot fills it from NVRAM's boot-args.
   XNU's arm_init copies the whole structure to its const_boot_args at once, so a write to iBoot's copy must land
   before the kernel starts — the same window as the tree — or reach the kernel's copy. Both are done: every
   boot_args-shaped structure the scan sees is patched, and after the first one is found the kernel's data range is
   searched for the copy (its DeviceTreeP and length name the same tree) and patched too. The argument is only
   appended, so a boot that already carries -v or another argument keeps it; one already there is left alone. */
#define BOOTARGS_CMDLINE 108
#define BOOTARGS_LINE_MAX 1024
static char bootargs_want[BOOTARGS_LINE_MAX];
static int bootargs_on, bootargs_logged, bootargs_found;
static uint64_t bootargs_slots[8];
static int nbootargs;
static uint64_t bootargs_dt_va, bootargs_dt_len, bootargs_phys, bootargs_top;
static int bootargs_copies_scanned, bootargs_copy_tries;
static double bootargs_copy_next;

static int bootargs_token(const char *line, const char *tok, size_t n) {
    for (const char *p = line; *p;) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) == n && !memcmp(p, tok, n)) return 1;
        p = e;
    }
    return 0;
}

/* Every argument in `want` (which may hold several, separated by spaces) is already a whole token of the line. */
static int bootargs_has(const char *line, const char *want) {
    for (const char *w = want; *w;) {
        while (*w == ' ') w++;
        const char *e = w;
        while (*e && *e != ' ') e++;
        if (!bootargs_token(line, w, (size_t)(e - w))) return 0;
        w = e;
    }
    return 1;
}

static void bootargs_remember(uint64_t off) {
    for (int i = 0; i < nbootargs; i++)
        if (bootargs_slots[i] == off) return;
    if (nbootargs < (int)(sizeof bootargs_slots / sizeof bootargs_slots[0])) bootargs_slots[nbootargs++] = off;
}

/* Append the wanted argument to the structure's CommandLine if it is not there. The string is checked to be
   NUL-terminated within the field before anything is written: a half-filled structure is left to the next poll. */
static void bootargs_patch_at(uint64_t off) {
    if (!bootargs_on || off + BOOTARGS_CMDLINE >= ram_size) return;
    uint8_t *b = ram + off;
    uint16_t rev = (uint16_t)(b[0] | b[1] << 8), ver = (uint16_t)(b[2] | b[3] << 8);
    if (rev < 2 || rev > 3 || ver < 1 || ver > 3) return;
    char *line = (char *)b + BOOTARGS_CMDLINE;
    size_t room = ram_size - off - BOOTARGS_CMDLINE;
    size_t cap = room < BOOTARGS_LINE_MAX ? room : BOOTARGS_LINE_MAX;
    size_t n = strnlen(line, cap);
    if (n == cap) return; /* not a command line (yet): the next poll sees the finished one */
    bootargs_remember(off);
    bootargs_found = 1;
    if (bootargs_has(line, bootargs_want)) return;
    size_t wl = strlen(bootargs_want);
    if (n + (n ? 1 : 0) + wl >= cap) {
        if (!bootargs_logged++) fprintf(stderr, "hengevm: boot args: no room in boot_args at RAM +%llx for \"%s\"\n",
                                        (unsigned long long)off, bootargs_want);
        return;
    }
    if (n) line[n++] = ' ';
    memcpy(line + n, bootargs_want, wl + 1);
    fprintf(stderr, "hengevm: boot args: \"%.*s\" written to boot_args at RAM +%llx after %.2f s\n",
            (int)((n + wl) < 120 ? n + wl : 120), line, (unsigned long long)off, now() - started);
}

/* The kernel's own copy of the structure: arm_init does const_boot_args = *args within its first instructions.
   Scan the kernel's data range for the DeviceTreeP/length pair the boot structure names; retried a few times, since
   the first structure may be found just before the kernel copies it. The patch itself is re-applied every poll. */
static void bootargs_find_copy(void) {
    if (!bootargs_on || bootargs_copies_scanned || !bootargs_found || !bootargs_dt_va) return;
    double t = now();
    if (t < bootargs_copy_next) return;
    bootargs_copy_next = t + 0.25;
    uint64_t from = bootargs_phys > ram_base ? bootargs_phys - ram_base : 0;
    uint64_t to = bootargs_top > ram_base && bootargs_top <= ram_base + ram_size ? bootargs_top - ram_base : ram_size;
    if (to - from > (768ull << 20)) to = from + (768ull << 20); /* kernel data sits just above physBase */
    if (to > ram_size) to = ram_size;
    int copies = 0, others = 0;
    for (uint64_t o = from & ~7ull; o + BOOTARGS_CMDLINE + 1 <= to; o += 8) {
        const uint8_t *p = ram + o;
        uint64_t q12;
        uint32_t q13;
        memcpy(&q12, p + 96, 8);
        if (q12 != bootargs_dt_va) continue;
        memcpy(&q13, p + 104, 4);
        if (q13 != bootargs_dt_len) continue;
        uint16_t rev = (uint16_t)(p[0] | p[1] << 8), ver = (uint16_t)(p[2] | p[3] << 8);
        if (rev < 2 || rev > 3 || ver < 1 || ver > 3) continue;
        fprintf(stderr, "hengevm: boot args: boot_args-shaped structure at RAM +%llx (after %.2f s)\n",
                (unsigned long long)o, now() - started);
        if (nbootargs && o != bootargs_slots[0]) others++; /* not the structure the fast scan patched: the kernel's copy */
        bootargs_patch_at(o);
        copies++;
    }
    fprintf(stderr, "hengevm: boot args: looked for the kernel's copy in RAM +%llx..+%llx: %d found\n",
            (unsigned long long)(from & ~7ull), (unsigned long long)to, copies);
    if (others || ++bootargs_copy_tries >= 8) bootargs_copies_scanned = 1; /* the kernel copies within milliseconds */
}

static void bootargs_enforce(void) {
    if (!bootargs_on) return;
    for (int i = 0; i < nbootargs; i++) bootargs_patch_at(bootargs_slots[i]);
    bootargs_find_copy();
}

/* Set from CPU 0's thread (vm.c) when iBoot has handed over to the kernel. */
static _Atomic int kernel_up;
void hv_dt_fixup_kernel_up(void) { kernel_up = 1; }

/* ---- the slot itself, before there is a tree to walk ----

   The property the kernel reads has to exist before csr_bootstrap does: it anchors on the slot, so a slot once
   found is re-checked on every poll (1 ms) and made to carry lp-sip0 again if anything re-emits it. The slot is
   an existing u64 property — lp-sip0 itself, or lp-stng taken over (the name changes, the size does not, so
   iBoot's own re-emission of asmb keeps it: see adt_sip). */

static void sip_slot_fix(uint8_t *s) {
    uint32_t sz;
    memcpy(&sz, s + 32, 4);
    if (sz == 4 && !strncmp((const char *)s, "lp-sip1", 32)) {
        /* csr_bootstrap takes CSR_ALLOW_UNAUTHENTICATED_ROOT from this u32 bool; keep it in step with the value. */
        uint32_t want = (sip_value & 0x800) ? 1 : 0, cur = 0;
        memcpy(&cur, s + 36, 4);
        if (cur == want) return;
        memcpy(s + 36, &want, 4);
        fprintf(stderr, "hengevm: device tree: SIP: lp-sip1 = %u written to the slot at +%llx\n", want,
                (unsigned long long)(s - ram));
        return;
    }
    if (sz != 8) return; /* an 8-byte slot: lp-sip0, or the lp-stng it takes over */
    int have = !strncmp((const char *)s, "lp-sip0", 32);
    if (!have && strncmp((const char *)s, "lp-stng", 32)) return;
    uint64_t cur = 0;
    memcpy(&cur, s + 36, 8);
    if (have && cur == sip_value) return;
    memcpy(s, sip0name, sizeof sip0name);
    memcpy(s + 36, &sip_value, 8);
    sip_slot_off = (uint64_t)(s - ram);
    fprintf(stderr, "hengevm: device tree: SIP configuration %#llx written to the slot at +%llx\n",
            (unsigned long long)sip_value, (unsigned long long)(s - ram));
}

static void sip_slot_remember(uint64_t off) {
    for (int i = 0; i < nsip_slots; i++)
        if (sip_slots[i] == off) return;
    if (nsip_slots < (int)(sizeof sip_slots / sizeof sip_slots[0])) sip_slots[nsip_slots++] = off;
}

/* Every slot once found, every poll: cheap reads, a write only when iBoot (or anything) changed it. */
static void sip_enforce_slots(void) {
    if (!sip_want) return;
    for (int i = 0; i < nsip_slots; i++)
        if (sip_slots[i] + 44 <= ram_size) sip_slot_fix(ram + sip_slots[i]);
}

/* Find lp-sip0/lp-stng/lp-sip1 property headers by name in the pages that hold data. Run while the scan is still
   looking for the tree (before boot_args): the slot's place is the only anchor that exists that early. */
static void sip_find_slots(void) {
    if (!sip_want) return;
    static const char *needles[] = {"lp-sip0", "lp-stng", "lp-sip1"};
    uint64_t pos = 0;
    while (pos + 8 <= ram_size) {
        while (pos < ram_size && !has_data(pos)) pos = (pos & ~(HPAGE - 1)) + HPAGE;
        uint64_t end = pos;
        while (end < ram_size && has_data(end)) end = (end & ~(HPAGE - 1)) + HPAGE;
        if (end > ram_size) end = ram_size;
        if (pos + 8 > end) { pos = end; continue; }
        for (int k = 0; k < 3; k++) {
            const uint8_t *p = ram + pos, *stop = ram + end;
            while (p < stop) {
                p = memmem(p, (size_t)(stop - p), needles[k], 7);
                if (!p) break;
                uint64_t off = (uint64_t)(p - ram);
                p += 7;
                if (off % 4 || off + 44 > ram_size) continue;
                uint8_t *s = ram + off;
                if (strncmp((const char *)s, needles[k], 32) || s[7]) continue; /* must be the whole 7-char name */
                uint32_t sz;
                memcpy(&sz, s + 32, 4);
                if (sz == 8 || sz == 4) {
                    sip_slot_remember(off);
                    sip_slot_fix(s);
                }
            }
        }
        pos = end;
    }
}

/* The chosen identity's ADT properties (id_active only). Returns 1 when `name` is one of them (handled, *changed
   counted, *taken its size after a growth), 0 to let the walk treat it as before. target-type and the product-type
   properties hold the model identifier macOS 27's System Information and auth daemons read. */
/* The board-side names (target-type, the product-type properties, target-sub-type, tagt, tatp, unique-model and the
   root compatible list) panic Sequoia 24G90 within seconds of the handoff, before the first frame (lab, 2026-12-12: a
   Mac Studio identity restarted at 24 s; the serials alone and the model with its name booted to the desktop). So they
   are written only for a lab boot with HV_IDENTITY_BOARD=1. */
static int id_board;
static int adt_identity(const char *name, uint8_t *data, uint32_t size, int depth, int *changed, uint32_t *taken) {
    if (want_model[0] && depth == 0 && !strcmp(name, "model")) {
        *changed += patch_real ? replace_identity(data, size, name, want_model, taken, 0)
                               : replace(data, size, STOCK_MODEL, want_model);
        return 1;
    }
    if (!id_board) goto name_and_serials;
    if (want_model[0] && (!strcmp(name, "target-type") ||
                          !strcmp(name, "prtp") || !strcmp(name, "fdr-product-type") || !strcmp(name, "sub-product-type"))) {
        *changed += patch_real ? replace_identity(data, size, name, want_model, taken, 0)
                               : replace(data, size, STOCK_MODEL, want_model);
        return 1;
    }
    if (want_model[0] && (!strcmp(name, "target-sub-type") || !strcmp(name, "tagt") || !strcmp(name, "unique-model") ||
                          !strcmp(name, "tatp"))) {
        int upper = strcmp(name, "tatp") != 0;
        char board[16];
        board_case(want_model, board, sizeof board, upper);
        *changed += patch_real ? replace_identity(data, size, name, board, taken, 0)
                               : replace(data, size, upper ? "VMA2MACOSAP" : "vma2macos", board);
        return 1;
    }
    if (depth == 0 && want_model[0] && !strcmp(name, "compatible")) {
        *changed += replace_compatible(data, size, want_model);
        return 1;
    }
name_and_serials:
    if (want_name[0] && !strcmp(name, "product-name")) {
        *changed += patch_real ? replace_identity(data, size, name, want_name, taken, 0)
                               : replace(data, size, STOCK_NAME, want_name);
        return 1;
    }
    int which = !strcmp(name, "serial-number") ? ID_SERIAL : !strcmp(name, "mlb-serial-number") ? ID_MLB
              : !strcmp(name, "model-number") ? ID_MODEL_NUMBER : !strcmp(name, "system-id") ? ID_SYSTEM_ID : -1;
    if (which < 0) return 0;
    *changed += identity_prop(which, data, size, taken);
    return 1;
}

/* Apple's ADT (m1n1 proxyclient/m1n1/adt.py): no magic. A node is {u32 prop_count,
   u32 child_count, prop_count properties, child_count child nodes}; a property is
   {char name[32], u32 size, u8 value[size & 0x7fffffff]}, each property 4-aligned.
   Patch identity properties by name and stock value — "model" by name leaves the
   "compatible" array (driver matching) alone, unless the Mac chose an identity.
   Returns bytes consumed, 0 on error. */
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
        uint32_t taken = size; /* a grown value (identity only) moved the rest of the tree along */
        if (memchr(name, 0, 32)) {
            if (id_active && adt_identity(name, p + off, size, depth, changed, &taken))
                ;
            else if (want_model[0] && !strcmp(name, "model"))
                *changed += replace(p + off, size, STOCK_MODEL, want_model);
            else if (want_name[0] && !strcmp(name, "product-name"))
                *changed += replace(p + off, size, STOCK_NAME, want_name);
            else if (!strcmp(name, "vmm-present"))
                *changed += vmm(p + off, size);
            else if (sleep_want && !strcmp(name, "sleep-disabled"))
                *changed += sleep_disabled(p + off, size);
        }
        off += (taken + 3) & ~3u;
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
        uint32_t taken = len;
        if (id_active && want_model[0] && ((id_board && (NAMED("target-type") || NAMED("prtp"))) || (depth == 1 && NAMED("model")))) {
            changed += patch_real ? replace_identity(data, len, "model", want_model, &taken, 0)
                                  : replace(data, len, STOCK_MODEL, want_model);
        } else if (id_active && want_name[0] && depth == 2 && in_product && NAMED("product-name")) {
            changed += patch_real ? replace_identity(data, len, "product-name", want_name, &taken, 0)
                                  : replace(data, len, STOCK_NAME, want_name);
        } else if (id_active && NAMED("serial-number")) {
            changed += identity_prop(ID_SERIAL, data, len, &taken);
        } else if (id_active && NAMED("mlb-serial-number")) {
            changed += identity_prop(ID_MLB, data, len, &taken);
        } else if (id_active && NAMED("model-number")) {
            changed += identity_prop(ID_MODEL_NUMBER, data, len, &taken);
        } else if (id_active && NAMED("system-id")) {
            changed += identity_prop(ID_SYSTEM_ID, data, len, &taken);
        } else if (depth == 1 && want_model[0] && NAMED("model")) {
            int r = replace(data, len, STOCK_MODEL, want_model);
            if (r) changed += r;
            else mismatch("model", data, len, STOCK_MODEL, want_model);
        } else if (depth == 2 && in_product && want_name[0] && NAMED("product-name")) {
            int r = replace(data, len, STOCK_NAME, want_name);
            if (r) changed += r;
            else mismatch("product-name", data, len, STOCK_NAME, want_name);
        } else if (NAMED("vmm-present")) {
            changed += vmm(data, len);
        } else if (sleep_want && NAMED("sleep-disabled")) {
            changed += sleep_disabled(data, len);
        }
#undef NAMED
        if (taken != len) break; /* a value that grew moved the rest of the block: this walk cannot go on from p */
    }
    return changed;
}

int hv_dt_fixup_blob(uint8_t *b, uint64_t avail) {
    HvDtbHeader h;
    if (!hv_dtb_header(b, avail, &h)) return 0;
    return hv_dt_fixup_walk(b, &h);
}

void hv_dt_fixup_set_identity(const HvPlatformId *id) {
    id_ready = 0;
    if (!id) return;
    memcpy(&id_pending, id, sizeof id_pending);
    id_ready = 1;
}

int hv_dt_fixup_start(uint8_t *r, uint64_t size, uint64_t base, const char *product_name, const char *model_id) {
    hv_dt_fixup_join(); /* an earlier machine's scan, if any, is gone before its state is reset */
    ram = r;
    ram_size = size;
    ram_base = base;
    want_name[0] = want_model[0] = 0;
    active = total_changed = ntracked = have_final = final_adt = diag = 0;
    final_off = final_len = 0;
    /* The identity set for this machine, or none: one shot, a later start does not inherit it. */
    memset(&identity, 0, sizeof identity);
    if (id_ready) memcpy(&identity, &id_pending, sizeof identity);
    id_ready = 0;
    memset(&id_pending, 0, sizeof id_pending);
    id_active = identity.serial[0] || identity.mlb[0];
    id_board = id_active && getenv("HV_IDENTITY_BOARD") && atoi(getenv("HV_IDENTITY_BOARD"));
    patch_real = identity_logged = 0;
    grow_root = NULL;
    final_span = final_pub_len = final_len_off = 0;
    have_final_len_off = 0;
    ntracked_adt = 0;
    property_scan_at = 0;
    ba_known = ba_off = 0;
    nsip_slots = 0;
    nbootargs = 0;
    bootargs_on = bootargs_logged = bootargs_found = bootargs_copies_scanned = 0;
    bootargs_dt_va = bootargs_dt_len = bootargs_phys = bootargs_top = 0;
    bootargs_copy_tries = 0;
    bootargs_copy_next = 0;
    kernel_up = 0;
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
    gpu_drew = 0;
    const char *sv = getenv("HV_SIP");
    /* The live variable (host/vm.c) is what the app uses. The device-tree write is a lab-only attempt at a
       boot-time route: HV_SIP_DT makes it run too, because taking over lp-stng is not something to do on a
       kernel whose local-policy handling has not been checked (docs/sip-off.md). */
    sip_want = sv && *sv && getenv("HV_SIP_DT") != NULL;
    sip_value = sip_want ? strtoull(sv, NULL, 0) : 0;
    sip_logged = 0;
    sip_dump_wanted = getenv("HV_SIP_DUMP") != NULL;
    sip_dumped = 0;
    sip_slot_off = 0;
    const char *ba = getenv("HV_BOOTARGS");
    if (ba && *ba) {
        if (strlen(ba) >= sizeof bootargs_want)
            fprintf(stderr, "hengevm: boot args: \"%s\" is too long for the command line; leaving it\n", ba);
        else {
            snprintf(bootargs_want, sizeof bootargs_want, "%s", ba);
            bootargs_on = 1;
        }
    }
    sleep_want = getenv("HV_NO_SLEEP_DT") == NULL;
    active = want_name[0] || want_model[0] || hide_vmm || sip_want || bootargs_on || sleep_want || id_active;
    if (active) {
        started = now();
        fprintf(stderr, "hengevm: device tree: watching for the guest's tree (name \"%s\", model \"%s\"%s%s%s%s)\n",
                want_name[0] ? want_name : "-", want_model[0] ? want_model : "-", hide_vmm ? ", vmm-present cleared later" : "",
                bootargs_on ? ", boot args appended" : "", sleep_want ? ", sleep-disabled cleared" : "",
                id_active ? ", Mac identity" : "");
        if (id_active)
            fprintf(stderr, "hengevm: device tree: identity serial %s, board serial %s, model number %s\n", identity.serial,
                    identity.mlb, identity.model_number[0] ? identity.model_number : "-");
    }
    return active;
}

/* Patch an ADT in place: strings changed, or -1 for no tree; *span_out its size after. Without an identity this is
   the plain walk. With one, the tree is measured first, so a value can grow within `room` bytes of root (room >= the
   tree's span; past it only a published buffer's slack). */
static int adt_patch(uint8_t *root, uint64_t avail, uint64_t room, uint64_t *span_out) {
    if (!id_active) {
        int ch = 0;
        uint64_t used = adt_walk(root, avail, 0, &ch);
        if (!used) return -1;
        if (span_out) *span_out = used;
        return ch;
    }
    uint64_t span = adt_skip(root, avail, 0);
    if (!span) return -1;
    if (room < span) room = span;
    grow_root = root;
    grow_span = span;
    grow_room = room;
    int changed = 0;
    adt_walk(root, room, 0, &changed);
    if (span_out) *span_out = grow_span;
    grow_root = NULL;
    return changed;
}

/* Say what the machine's tree holds for the identity, once: the log then shows which property a guest reads. */
static void log_identity_node(const uint8_t *p, uint64_t avail, int depth, int *left) {
    if (depth > 64 || avail < 8 || *left <= 0) return;
    uint32_t nprop = le32(p), nchild = le32(p + 4);
    if (nprop > 4096 || nchild > 4096) return;
    static const char *wanted[] = {"model", "target-type", "product-name", "serial-number", "mlb-serial-number",
                                   "model-number", "compatible"};
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return;
        const char *name = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return;
        for (size_t k = 0; k < sizeof wanted / sizeof wanted[0] && *left > 0 && memchr(name, 0, 32); k++) {
            if (strcmp(name, wanted[k])) continue;
            char value[25];
            uint32_t n = 0;
            while (n < size && n < sizeof value - 1 && p[off + n] >= 0x20 && p[off + n] <= 0x7e) value[n] = (char)p[off + n], n++;
            value[n] = 0;
            fprintf(stderr, "hengevm: device tree:   %s = \"%s\" (%u bytes)\n", name, value, size);
            (*left)--;
        }
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild && *left > 0; i++) {
        if (off >= avail) return;
        uint64_t used = adt_skip(p + off, avail - off, depth + 1);
        if (!used) return;
        log_identity_node(p + off, used, depth + 1, left);
        off += used;
    }
}

/* Rewrite the held final tree in its own format. */
static int patch_final(void) {
    patch_real = id_active; /* boot_args names the final tree: it is this machine's */
    if (final_adt && id_active) {
        /* Published length plus the slack a grown value needs: a slot iBoot made eight bytes wide holds the whole
           serial only if the tree may grow. A grown tree is longer than the length boot_args published, so that is
           published too, or the kernel copies a tree missing its tail. */
        uint64_t span = final_span ? final_span : final_len;
        uint64_t bound = (final_len > span ? final_len : span) + 64;
        if (bound > ram_size - final_off) bound = ram_size - final_off;
        int ch = adt_patch(ram + final_off, bound, bound, &span);
        if (ch < 0) return 0;
        if (span > final_pub_len && have_final_len_off) {
            uint32_t len32 = (uint32_t)span; /* DeviceTreeLength is a u32; the command line starts right after it */
            memcpy(ram + final_len_off, &len32, 4);
            final_pub_len = span;
        }
        if (span > final_len) final_len = span;
        final_span = span;
        adt_sip(ram + final_off, final_len);
        return ch;
    }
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
    uint64_t span = 0;
    patch_real = id_active; /* boot_args, or a stock name or serial-number, names this tree: it is this machine's */
    if (is_dtb(b, len)) {
        n = hv_dt_fixup_blob(b, len);
    } else {
        /* With an identity, room past the published length: a short slot grows into the buffer's slack, and
           patch_final publishes the longer length. */
        uint64_t room = id_active ? len + 64 : len;
        if (room > ram_size - offset) room = ram_size - offset;
        int ch = adt_patch(b, id_active ? room : len, room, &span);
        if (ch < 0) return 0; /* neither an FDT blob nor an ADT */
        adt = 1;
        adt_sip(b, len); /* logs its own write; SIP is not one of the string counts */
        n = ch;
        if (id_active && !identity_logged) {
            identity_logged = 1;
            int left = 9;
            log_identity_node(b, span, 0, &left);
        }
    }
    have_final = 1;
    final_off = offset;
    final_len = len;
    final_adt = adt;
    final_pub_len = len;
    final_span = span;
    have_final_len_off = 0;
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
    patch_real = 0; /* only the stock strings: this may be another machine's tree */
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

static void find_boot_args_tree_limit(uint64_t limit) {
    if (limit > ram_size) limit = ram_size; /* the fast window is 768 MB; a small test RAM is smaller */
    if (have_final && !(bootargs_on && !bootargs_found)) return;
    for (uint64_t off = 0; off + 0x1000 <= limit && active; off += 0x4000) {
        if (!has_data(off)) continue;
        const uint64_t *q = (const uint64_t *)(ram + off);
        const uint16_t *h = (const uint16_t *)(ram + off);
        if (h[0] < 2 || h[0] > 3 || h[1] < 1 || h[1] > 3) continue; /* revision, version */
        if (q[1] >> 40 != 0xfffffe || q[2] < ram_base || q[2] >= ram_base + ram_size || q[3] == 0 || q[3] > ram_size)
            continue;
        if (bootargs_on) {
            /* The structure's own values, for the kernel-copy scan: the tree pointer, physBase and topOfKernelData. */
            if (!bootargs_found && q[12] >> 40 == 0xfffffe && q[13] >= 40 && q[13] <= (1u << 20)) {
                bootargs_dt_va = q[12];
                bootargs_dt_len = (uint32_t)q[13];
                bootargs_phys = q[2];
                bootargs_top = q[4];
            }
            bootargs_patch_at(off);
        }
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
        for (int c = 0; c < 2 && !have_final; c++) {
            uint64_t dt_pa = dt_phys(cand[c], q[1], q[2]);
            uint32_t dt_len = clen[c];
            if (dt_pa < ram_base || dt_pa - ram_base + 40 > ram_size || dt_len < 40 || dt_len > (1u << 20) ||
                dt_pa - ram_base + dt_len > ram_size) continue;
            uint64_t dt_off = dt_pa - ram_base;
            if (looks_like_tree(ram + dt_off, dt_len) && hv_dt_fixup_tree(dt_off, dt_len)) {
                ba_off = off, ba_known = 1;
                atomic_store(&display_hint, off);
                if (c == 0) final_len_off = off + 104, have_final_len_off = 1; /* where a grown tree's length goes */
                return;
            }
        }
    }
}

/* The whole RAM: the scan pass's look, and the fallback when the fast window below misses. */
static void find_boot_args_tree(void) { find_boot_args_tree_limit(ram_size); }

/* iBoot's own allocations (boot_args, the ADT) land in the first few hundred MB in every lab run (127-154 MB up);
   this look is cheap enough for every poll, so the SIP write can go in within a millisecond of the handoff — XNU
   reaches csr_bootstrap within about ten of it (lab, 2026-12-10). */
static void find_boot_args_tree_soon(void) { find_boot_args_tree_limit(768ull << 20); }

/* iBoot can finalise the kernel's tree in a copy of its own and move boot_args' DeviceTreeP to it (the reason the
   identity rewrite also anchors on the strings themselves). Follow that pointer every poll, so the SIP write goes
   into whatever tree the kernel reads, and a slot iBoot re-emitted on the way is split again. Only the SIP lab. */
static void follow_boot_args(void) {
    if (!ba_known) return;
    const uint64_t *q = (const uint64_t *)(ram + ba_off);
    const uint16_t *h = (const uint16_t *)(ram + ba_off);
    if (h[0] < 2 || h[0] > 3 || h[1] < 1 || h[1] > 3) return;
    if (q[1] >> 40 != 0xfffffe || q[2] < ram_base || q[2] >= ram_base + ram_size || q[3] == 0 || q[3] > ram_size) return;
    uint64_t dt_pa = dt_phys(q[12], q[1], q[2]);
    uint32_t dt_len = (uint32_t)q[13];
    if (dt_pa < ram_base || dt_pa - ram_base + 40 > ram_size || dt_len < 40 || dt_len > (1u << 20) ||
        dt_pa - ram_base + dt_len > ram_size) return;
    uint64_t dt_off = dt_pa - ram_base;
    if (dt_off == final_off && (dt_len == final_len || (id_active && dt_len == final_pub_len))) return;
    uint8_t *b = ram + dt_off;
    int adt = !is_dtb(b, dt_len);
    if (adt && !adt_skip(b, dt_len, 0)) return; /* not a whole tree yet; the next poll retries */
    fprintf(stderr, "hengevm: device tree: boot_args' tree moved to RAM +%llx (%u bytes, %s); following\n",
            (unsigned long long)dt_off, dt_len, adt ? "Apple ADT" : "FDT");
    final_off = dt_off, final_len = dt_len, final_adt = adt;
    final_pub_len = dt_len, final_span = 0;
    final_len_off = ba_off + 104, have_final_len_off = 1;
    int n = patch_final();
    if (n) {
        fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s\n",
                (unsigned long long)dt_off, n, n == 1 ? "" : "s");
        total_changed += n;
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

/* ---- the identity's own anchors (id_active only) ----

   A tree is not always one boot_args names: on macOS 27's installer and recovery stages no readable boot_args names an
   ADT, and on Sonoma iBoot builds a tree whose name is already the chosen one while its serial, board serial, model
   number and UUID are still the firmware's. The tree's own boot-tree shape (/product beside /arm-io) and its
   serial-number property anchor it then; it is patched in place and re-patched every pass. (Upstream's iDream port.) */
static void track_adt(uint64_t off, uint64_t span) {
    for (int i = 0; i < ntracked_adt; i++) {
        if (tracked_adt[i] != off) continue;
        if (span > tracked_adt_span[i]) tracked_adt_span[i] = span;
        return;
    }
    if (ntracked_adt < 8) tracked_adt[ntracked_adt] = off, tracked_adt_span[ntracked_adt++] = span;
}

static int in_tracked_adt(uint64_t hoff) {
    for (int i = 0; i < ntracked_adt; i++)
        if (hoff >= tracked_adt[i] && hoff < tracked_adt[i] + tracked_adt_span[i]) return 1;
    return 0;
}

/* The ADT root that holds RAM offset hoff and is a boot tree (/product and /arm-io): its offset, or UINT64_MAX.
   name_at: hoff must be /product's product-name value (the stock-name anchor), else any byte inside the tree. */
static uint64_t boot_adt_holding(uint64_t hoff, int name_at) {
    uint64_t floor = hoff > (1u << 21) ? hoff - (1u << 21) : 0; /* a boot tree is under 1 MB */
    for (uint64_t r = hoff & ~3ull; r > floor; r -= 4) {
        if (!has_data(r)) {
            r &= ~(HPAGE - 1);
            continue;
        }
        uint32_t nprop = le32(ram + r), nchild = le32(ram + r + 4);
        if (!nprop || nprop > 256 || !nchild || nchild > 256) continue;
        uint64_t span = adt_skip(ram + r, ram_size - r, 0);
        if (!span || hoff >= r + span) continue;
        uint64_t prod = adt_child(ram + r, span, "product");
        if (!prod || !adt_child(ram + r, span, "arm-io")) continue;
        if (name_at) {
            uint32_t psz = 0;
            uint64_t pn = adt_prop(ram + r + prod, span - prod, "product-name", &psz);
            if (!pn || r + prod + pn + 36 != hoff) continue;
        }
        return r;
    }
    return UINT64_MAX;
}

static int patch_boot_adt(uint64_t r, const char *why) {
    uint64_t span = adt_skip(ram + r, ram_size - r, 0);
    if (!span) return 0;
    /* No published buffer size: iBoot's tree buffers carry a few kilobytes more than the tree, so a short serial may
       use a little of that; values that already fit never touch a byte past the tree. */
    uint64_t room = r + span + 64 <= ram_size ? span + 64 : span, after = span;
    patch_real = 1;
    int changed = adt_patch(ram + r, room, room, &after);
    if (changed < 0) return 0;
    track_adt(r, after);
    fprintf(stderr, "hengevm: device tree: an ADT at RAM +%llx (%llu bytes, %s): rewrote %d identity string%s in place\n",
            (unsigned long long)r, (unsigned long long)span, why, changed, changed == 1 ? "" : "s");
    total_changed += changed;
    return 1;
}

/* Every copy of a tree carrying serial-number, not only the first: iBoot's template precedes the tree it builds the
   final one from, and patching the template alone left the firmware's serial in the tree the kernel got. */
static void find_by_property(void) {
    if (!id_active) return;
    double t = now();
    if (t - property_scan_at < 1) return; /* the scan repeats; this need not run on each pass */
    property_scan_at = t;
    static const char marker[] = "serial-number";
    uint64_t pos = 0;
    int hits = 0;
    while (pos + sizeof marker <= ram_size && hits < 64 && active) {
        while (pos < ram_size && !has_data(pos)) pos = (pos & ~(HPAGE - 1)) + HPAGE;
        uint64_t end = pos;
        while (end < ram_size && has_data(end)) end = (end & ~(HPAGE - 1)) + HPAGE;
        if (end > ram_size) end = ram_size;
        if (pos + sizeof marker > end) {
            pos = end;
            continue;
        }
        const uint8_t *hit = memmem(ram + pos, end - pos, marker, sizeof marker);
        if (!hit) {
            pos = end;
            continue;
        }
        uint64_t hoff = (uint64_t)(hit - ram);
        pos = hoff + sizeof marker;
        hits++;
        if (in_tracked_adt(hoff)) continue;
        if (have_final && hoff >= final_off && hoff < final_off + (final_span > final_len ? final_span : final_len)) continue;
        int in_fdt = 0;
        for (int i = 0; i < ntracked; i++)
            if (tracked[i] + 40 <= ram_size && is_dtb(ram + tracked[i], ram_size - tracked[i]) && hoff >= tracked[i] &&
                hoff < tracked[i] + be32(ram + tracked[i] + 4))
                in_fdt = 1;
        if (in_fdt) continue;
        uint64_t r = boot_adt_holding(hoff, 0);
        if (r != UINT64_MAX) patch_boot_adt(r, "carries serial-number");
    }
}

static void find_by_string(void) {
    if (have_final) {
        find_by_property();
        return;
    }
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
        if (found) {
            find_by_property(); /* other copies may still be waiting */
            return;
        }
        if (id_active) {
            uint64_t r = boot_adt_holding(hoff, 1);
            if (r != UINT64_MAX && patch_boot_adt(r, "its product name, no boot_args naming it")) {
                find_by_property();
                return;
            }
        }
        if (hits <= 3)
            fprintf(stderr, "hengevm: device tree: no tree magic before the string at +%llx; patching the string\n",
                    (unsigned long long)hoff);
        patch_name_in_place(hoff);
        pos = hoff + nlen;
    }
    find_by_property();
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
    for (int i = 0; i < ntracked_adt; i++) { /* identity only: the ADTs its anchors found */
        uint64_t off = tracked_adt[i];
        if (off >= ram_size) continue;
        uint64_t room = tracked_adt_span[i] + 64, after = tracked_adt_span[i];
        if (room > ram_size - off) room = ram_size - off;
        patch_real = 1;
        int n = adt_patch(ram + off, room, room, &after);
        if (n > 0) {
            if (after > tracked_adt_span[i]) tracked_adt_span[i] = after;
            fprintf(stderr, "hengevm: device tree (ADT) at RAM +%llx: rewrote %d string%s again\n",
                    (unsigned long long)off, n, n == 1 ? "" : "s");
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
    if (active) sip_find_slots();
    if (active) find_boot_args_tree();
    if (active) find_by_string();
}

/* HV_SIP=0xNN (lab): what the held tree's /chosen/asmb and the slot hold right now, and where boot_args points —
   to see whether iBoot rebuilds the final tree somewhere else after the fixup took its copy. Driven by the input
   file's "sipdump" line. */
void hv_dt_fixup_sip_dump(void) {
    fprintf(stderr, "hengevm: sipdump: want %d, slot +%llx, final %d\n", sip_want, (unsigned long long)sip_slot_off,
            have_final && active);
    if (have_final && final_adt) {
        uint8_t *tree = ram + final_off;
        uint64_t c = adt_child(tree, final_len, "chosen");
        uint64_t a = c ? adt_child(tree + c, final_len - c, "asmb") : 0;
        if (!a) {
            fprintf(stderr, "  final tree +%llx: no /chosen/asmb\n", (unsigned long long)final_off);
        } else {
            uint8_t *node = tree + c + a;
            uint64_t avail = final_len - c - a;
            uint32_t np = le32(node);
            fprintf(stderr, "  final tree +%llx (%llu bytes): asmb nprop %u child %u\n",
                    (unsigned long long)final_off, (unsigned long long)final_len, np, le32(node + 4));
            uint64_t off = 8;
            for (uint32_t i = 0; i < np && off + 36 <= avail; i++) {
                uint32_t sz = le32(node + off + 32) & 0x7fffffff;
                uint64_t v = 0;
                if (sz >= 8) memcpy(&v, node + off + 36, 8);
                fprintf(stderr, "    [%u] \"%.31s\" size %u value0 %016llx at +%llx\n", i, node + off, sz,
                        (unsigned long long)v, (unsigned long long)(final_off + c + a + off));
                off += 36 + ((sz + 3) & ~3u);
            }
        }
    }
    if (sip_slot_off) {
        fprintf(stderr, "  slot:");
        for (int k = 0; k < 84; k++) fprintf(stderr, "%s%02x", k % 16 ? "" : " ", ram[sip_slot_off + k]);
        fprintf(stderr, "\n");
    }
    int n = 0;
    for (uint64_t off = 0; off + 0x1000 <= ram_size && n < 4; off += 0x4000) {
        const uint64_t *q = (const uint64_t *)(ram + off);
        const uint16_t *h = (const uint16_t *)(ram + off);
        if (h[0] < 2 || h[0] > 3 || h[1] < 1 || h[1] > 3) continue;
        if (q[1] >> 40 != 0xfffffe || q[2] < ram_base || q[2] >= ram_base + ram_size || q[3] == 0 || q[3] > ram_size) continue;
        for (int c = 0; c < 2; c++) { /* both DeviceTreeP candidates, q[12] and q[11]: whichever XNU uses */
            uint64_t v = c ? q[11] : q[12], pa = dt_phys(v, q[1], q[2]);
            uint32_t len = c ? (uint32_t)q[12] : (uint32_t)q[13];
            fprintf(stderr, "  boot_args +%llx: cand%d %llx -> phys %llx (final +%llx), len %u%s\n", (unsigned long long)off,
                    c ? 11 : 12, (unsigned long long)v, (unsigned long long)pa, (unsigned long long)(ram_base + final_off), len,
                    c ? " [q11]" : " [q12]");
            if (pa >= ram_base && pa - ram_base + 40 <= ram_size && len >= 40 && len <= (1u << 20) && pa - ram_base + len <= ram_size) {
                uint8_t *t = ram + (pa - ram_base);
                if (looks_like_tree(t, len)) {
                    uint64_t cb = adt_child(t, len, "chosen");
                    uint64_t ab = cb ? adt_child(t + cb, len - cb, "asmb") : 0;
                    uint8_t *node = ab ? t + cb + ab : NULL;
                    uint32_t sz = 0;
                    uint64_t sip = node ? adt_prop(node, len - cb - ab, "lp-sip0", &sz) : 0;
                    uint64_t rp = node ? adt_prop(node, len - cb - ab, "lp-rpnh", &sz) : 0;
                    fprintf(stderr, "    %s tree: %s asmb, %s\n", c ? "q11" : "q12",
                            node ? "has" : "no",
                            sip ? "lp-sip0" : rp ? "lp-rpnh" : "neither");
                } else fprintf(stderr, "    not a tree\n");
            }
        }
        n++;
    }
    if (!n) fprintf(stderr, "  no boot_args in RAM now\n");
    /* every raw copy of the slot in RAM: lp-sip0 itself (and every copy of it there is now) */
    uint64_t pos = 0;
    int hits = 0;
    while (pos + 16 <= ram_size && hits < 8) {
        while (pos < ram_size && !has_data(pos)) pos = (pos & ~(HPAGE - 1)) + HPAGE;
        uint64_t end = pos;
        while (end < ram_size && has_data(end)) end = (end & ~(HPAGE - 1)) + HPAGE;
        if (end > ram_size) end = ram_size;
        if (pos + 12 > end) { pos = end; continue; }
        const uint8_t *p = ram + pos, *stop = ram + end;
        while (p < stop) {
            p = memmem(p, (size_t)(stop - p), "lp-sip0", 7);
            if (!p) break;
            uint64_t off = (uint64_t)(p - ram);
            p += 7;
            if (off % 4 || off + 44 > ram_size) continue;
            uint8_t *s = ram + off;
            if (strncmp((const char *)s, "lp-sip0", 32) || s[7]) continue;
            uint32_t sz = le32(s + 32);
            uint64_t v = 0;
            if (sz >= 8) memcpy(&v, s + 36, 8);
            fprintf(stderr, "  slot at +%llx: size %u value0 %016llx\n", (unsigned long long)off, sz, (unsigned long long)v);
            hits++;
        }
        pos = end;
    }
    if (!hits) fprintf(stderr, "  no lp-sip0 in RAM\n");
}

static int vmm_pending(void) {
    return gpu_drew && hide_vmm && !vmm_now;
}

void hv_dt_fixup_clear_vmm(void) {
    if (!vmm_pending()) return;
    vmm_now = 1;
    int n = have_final ? patch_final() : 0;
    if (n) fprintf(stderr, "hengevm: device tree: vmm-present cleared after %.0f s (kern.hv_vmm_present 0: Core ML may use the GPU)\n", now() - started);
    else fprintf(stderr, "hengevm: device tree: vmm-present: %s\n", have_final ? "not 1 in the boot tree; left as it is"
                                                                              : "no boot tree held (a resumed Mac keeps what it had)");
    total_changed += n;
}

/* CPU 0 has just switched to the kernel's vectors: iBoot has handed over and boot_args names the tree. Patch it
   here, on the CPU thread, before the kernel's startup runs csr_bootstrap; the scan thread's 1 ms poll can be a few
   milliseconds late when iBoot creates the final tree at the handoff (lab, 2026-12-11: a write at 3.16 s lost to a
   kernel that started at 3.0 s). */
void hv_dt_fixup_handoff(void) {
    pthread_mutex_lock(&fixup_mu);
    if (!active) { pthread_mutex_unlock(&fixup_mu); return; }
    /* The identity has the same race as the SIP write: the kernel copies the tree into its registry within
       milliseconds of the handoff, so it is written here too, before the kernel's startup runs. */
    int at_handoff = sip_want || id_active;
    if (at_handoff && !have_final) {
        find_boot_args_tree_soon();
        find_boot_args_tree();
    }
    if (have_final) {
        if (at_handoff) {
            follow_boot_args();
            sip_enforce_slots();
            int n = patch_final();
            if (n) fprintf(stderr, "hengevm: device tree (handoff) at RAM +%llx: rewrote %d string%s\n",
                           (unsigned long long)final_off, n, n == 1 ? "" : "s");
        }
    }
    if (bootargs_on) {
        if (!bootargs_found) find_boot_args_tree_soon();
        bootargs_enforce();
    }
    pthread_mutex_unlock(&fixup_mu);
}

static void poll_locked(void) {
    if (!active) return;
    double t = now();
    /* The boot-args write waits for the handoff, which on a slow host can be minutes after the engine starts; the
       identity work is normally long done by the GPU's first frame before that. */
    double give_up = bootargs_on ? 600.0 : GIVE_UP;
    if (t - started > give_up) {
        fprintf(stderr, "hengevm: device tree: giving up after %.0f s (%d rewritten)\n", give_up, total_changed);
        active = 0;
        return;
    }
    sip_enforce_slots(); /* before the tree is found the slot is the anchor; after, it repairs a re-emitted one */
    bootargs_enforce();  /* boot_args and the kernel's copy: append the lab's command line and keep it */
    /* The scan pass may be tens of milliseconds away, and XNU reaches csr_bootstrap within that of the handoff
       (lab, 2026-12-10): look for boot_args on every poll while the SIP write is waiting for it. The boot-args
       write has the same race with arm_init's copy, so from the handoff on it searches this fast window too. */
    if ((sip_want && !have_final) || (bootargs_on && !bootargs_found && kernel_up)) find_boot_args_tree_soon();
    /* The final tree, once boot_args has named it: re-patch at once, no throttle. */
    if (have_final) {
        if (sip_want || id_active) follow_boot_args(); /* iBoot may move the tree it hands the kernel; write where it reads */
        if (sip_dump_wanted && !sip_dumped) hv_dt_fixup_sip_dump(), sip_dumped = 1;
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

void hv_dt_fixup_poll(void) {
    pthread_mutex_lock(&fixup_mu);
    poll_locked();
    pthread_mutex_unlock(&fixup_mu);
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
    while (!quit && (active || vmm_pending())) {
        if (active) hv_dt_fixup_poll();
        else if (!quit && now() - started >= hide_vmm) hv_dt_fixup_clear_vmm();
        nap(active ? 1000 : 250000);
    }
    return NULL;
}

void hv_dt_fixup_run(void) {
    if (scan_running) return;
    if (paused_at) {
        started += now() - paused_at;
        paused_at = 0;
    }
    quit = 0;
    if (pthread_create(&scan_tid, NULL, scan_thread, NULL) == 0) scan_running = 1;
}

void hv_dt_fixup_stop(void) {
    if (!active) return;
    fprintf(stderr, "hengevm: device tree: the GPU drew after %llu passes (%llu tree magic seen, %llu valid, %llu name strings); %d string%s rewritten%s\n",
            (unsigned long long)passes, (unsigned long long)magic_seen, (unsigned long long)magic_valid,
            (unsigned long long)string_hits, total_changed, total_changed == 1 ? "" : "s",
            total_changed ? "" : ", the guest keeps its own name");
    gpu_drew = 1;
    active = 0;
}

void hv_dt_fixup_stop_asleep(void) {
    if (!active) return;
    fprintf(stderr, "hengevm: device tree: the Mac went to sleep %.0f s into the watch; it ends (%d string%s rewritten)\n",
            now() - started, total_changed, total_changed == 1 ? "" : "s");
    active = 0;
}

int hv_dt_fixup_pause(void) {
    if (!scan_running) return 0;
    /* Stop even a multi-GB scan between pages. Once it is joined the
       partially booted Mac can safely keep its discovery state. */
    int scanning = active;
    hv_dt_fixup_join();
    active = scanning;
    paused_at = now();
    return scanning || vmm_pending();
}

void hv_dt_fixup_join(void) {
    paused_at = 0;
    active = 0; /* quietly: the scan loops check it, so the thread leaves within a step */
    pthread_mutex_lock(&nap_mu);
    quit = 1;
    pthread_cond_broadcast(&nap_cv);
    pthread_mutex_unlock(&nap_mu);
    if (scan_running) {
        if (!pthread_equal(scan_tid, pthread_self())) pthread_join(scan_tid, NULL);
        scan_running = 0;
    }
    atomic_store(&display_hint, UINT64_MAX);
}
