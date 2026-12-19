#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/mman.h>
/* host/dt_fixup.c: the identity rewrite, on crafted device trees. The blob
   builder lays out a v17 tree the way the firmware's comes: root `model`,
   /product/product-name, and neighbours that must not move. */
#include "dt_fixup.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static uint8_t blob[8192];
static uint32_t spos, stroff, strpos, last_len_off;

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void b_reset(void) {
    memset(blob, 0, sizeof blob);
    spos = 40 + 16; /* header, then one empty reservation entry */
    stroff = 4096;
    strpos = 0;
}
static void b_begin(const char *name) {
    put32(blob + spos, 1);
    spos += 4;
    uint32_t n = (uint32_t)strlen(name) + 1;
    memcpy(blob + spos, name, n);
    spos += (n + 3) & ~3u;
}
static void b_end(void) {
    put32(blob + spos, 2);
    spos += 4;
}
static void b_prop_slot(const char *name, const char *value, uint32_t slot) {
    uint32_t nameoff = strpos, nn = (uint32_t)strlen(name) + 1;
    memcpy(blob + stroff + strpos, name, nn);
    strpos += nn;
    uint32_t vn = (uint32_t)strlen(value) + 1;
    last_len_off = spos + 4;
    put32(blob + spos, 3);
    put32(blob + spos + 4, slot);
    put32(blob + spos + 8, nameoff);
    memcpy(blob + spos + 12, value, vn);
    memset(blob + spos + 12 + vn, 0, slot - vn);
    spos += 12 + ((slot + 3) & ~3u);
}
static void b_prop(const char *name, const char *value) {
    b_prop_slot(name, value, (uint32_t)strlen(value) + 1);
}
static void b_finish(void) {
    put32(blob + spos, 9);
    spos += 4;
    put32(blob + 0, 0xd00dfeed);
    put32(blob + 4, stroff + strpos); /* the strings block sits past the struct, inside totalsize */
    put32(blob + 8, 40 + 16);
    put32(blob + 12, stroff);
    put32(blob + 16, 40);
    put32(blob + 20, 17);
    put32(blob + 24, 16);
    put32(blob + 28, 0);
    put32(blob + 32, strpos);
    put32(blob + 36, spos - (40 + 16));
}
/* The firmware's tree, as far as identity goes. name_off receives the offset of
   product-name's length field, so the test can check it never moves. */
static void b_vmapple(const char *product_name, uint32_t *name_len_off) {
    b_reset();
    b_begin("");
    b_prop("model", "VirtualMac2,1");
    b_prop("compatible", "VMA2MACOSAP");
    b_begin("product");
    b_prop("product-name", product_name);
    if (name_len_off) *name_len_off = last_len_off;
    b_prop("product-soc-name", "Apple M1 (Virtual)");
    b_prop("product-description", "virtual machine for ARM-v8.4 with Apple Silicon extensions");
    b_end();
    b_begin("chosen");
    b_prop("boot-args", "");
    b_end();
    b_end();
    b_finish();
}

static void b_sleep(uint32_t *len_off) {
    b_reset();
    b_begin("");
    b_begin("defaults");
    b_prop_slot("sleep-disabled", "\x01", 4);
    if (len_off) *len_off = last_len_off;
    b_end();
    b_end();
    b_finish();
}

static void test_sleep_disabled(void) {
    uint32_t off = 0;
    b_sleep(&off);
    /* The sleep fixup alone keeps the scan active, with no identity, VMM or boot-arg work configured. */
    unsetenv("HV_NO_SLEEP_DT");
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, NULL, NULL) == 1);
    setenv("HV_NO_SLEEP_DT", "1", 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1);
    CHECK(memmem(blob, get32(blob + 4), "sleep-disabled", 14));
    CHECK(get32(blob + off) == 4);
    CHECK(blob[off + 8] == 0 && blob[off + 9] == 0 && blob[off + 10] == 0 && blob[off + 11] == 0);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0); /* already clear */
}

static void test_both(void) {
    uint32_t len_off = 0;
    b_vmapple("Apple Virtual Machine 1", &len_off);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 2);
    CHECK(memcmp(blob + len_off + 8, "iPhone 17 Pro\0", 14) == 0);
    CHECK(get32(blob + len_off) == 24);                    /* the property keeps its length */
    for (uint32_t i = 14; i < 24; i++) CHECK(blob[len_off + 8 + i] == 0); /* NUL-padded */
    CHECK(!memmem(blob, get32(blob + 4), "Apple Virtual Machine 1", 24));
    CHECK(!memmem(blob, get32(blob + 4), "VirtualMac2,1", 12));
    CHECK(memmem(blob, get32(blob + 4), "iPhone18,1", 10));
    CHECK(memmem(blob, get32(blob + 4), "Apple M1 (Virtual)", 17)); /* the chip is the cfg region's business */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* a second pass changes nothing */
}

static void test_name_only(void) {
    b_vmapple("Apple Virtual Machine 1", NULL);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1);
    CHECK(memmem(blob, get32(blob + 4), "VirtualMac2,1", 12));
}

static void test_too_long(void) {
    uint32_t len_off = 0;
    b_vmapple("Apple Virtual Machine 1", &len_off);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "A name far too long for the slot", NULL) == 0); /* nothing fits: nothing to do */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);
    CHECK(memcmp(blob + len_off + 8, "Apple Virtual Machine 1", 24) == 0);
}

static void test_other_tree(void) {
    b_vmapple("Some Other Machine", NULL);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1); /* the model is stock; the name is not ours to touch */
    CHECK(memmem(blob, get32(blob + 4), "Some Other Machine", 19));
}

static void test_garbage(void) {
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    b_reset();
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* all zero */
    CHECK(hv_dt_fixup_blob(blob, 10) == 0);                /* truncated header */
    b_vmapple("Apple Virtual Machine 1", NULL);
    CHECK(hv_dt_fixup_blob(blob, 40) == 0);                /* header only */
    put32(blob + 4, 0xffffffff);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* totalsize lies */
    b_vmapple("Apple Virtual Machine 1", NULL);
    put32(blob + 8, 0xffff0000);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* struct offset lies */
    b_vmapple("Apple Virtual Machine 1", NULL);
    put32(blob + (40 + 16) + 4 + 4 + 4, 0xffffff00);         /* first property's length lies (BEGIN_NODE, name "", PROP) */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);
}

static void test_scan(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    memcpy(ram + 0x10000, blob, get32(blob + 4));
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    hv_dt_fixup_poll(); /* the first pass scans at once */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    hv_dt_fixup_poll(); /* throttled: a no-op, and safe */
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 0);
    hv_dt_fixup_poll();
    free(ram);
}

static void test_oversized_slot(void) {
    b_reset();
    b_begin("");
    b_prop("model", "VirtualMac2,1");
    b_begin("product");
    b_prop_slot("product-name", "Apple Virtual Machine 1", 64); /* a fixed-size slot, NUL-padded */
    uint32_t len_off = last_len_off;
    b_end();
    b_end();
    b_finish();
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1);
    CHECK(get32(blob + len_off) == 64); /* the slot keeps its size */
    CHECK(memcmp(blob + len_off + 8, "iPhone 17 Pro\0", 14) == 0);
    for (uint32_t i = 14; i < 64; i++) CHECK(blob[len_off + 8 + i] == 0);
}

static void test_final_tree(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    uint32_t total = get32(blob + 4);
    memcpy(ram + 0x8000, blob, total);
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    CHECK(hv_dt_fixup_tree(0x8000, total) == 1); /* boot_args named it */
    CHECK(hv_dt_fixup_tree(0, 0) == 1);          /* already held */
    hv_dt_fixup_poll();                          /* patches the final tree at once, no throttle */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    hv_dt_fixup_stop();
    hv_dt_fixup_poll();                          /* inactive: safe */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL) == 1);
    CHECK(hv_dt_fixup_tree(0x9000, 100) == 0);   /* no tree at that address */
    free(ram);
}

/* A Mac that went to sleep ends the watch: its final tree is not re-patched any more. */
static void test_stop_asleep(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    uint32_t total = get32(blob + 4);
    memcpy(ram + 0x8000, blob, total);
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL) == 1);
    CHECK(hv_dt_fixup_tree(0x8000, total) == 1);
    hv_dt_fixup_poll();
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    hv_dt_fixup_stop_asleep();
    memcpy(ram + 0x8000, blob, total); /* the stock tree again */
    hv_dt_fixup_poll();
    CHECK(!memmem(ram, size, "iPhone 17 Pro", 13));
    hv_dt_fixup_stop_asleep(); /* a second time: nothing to end */
    free(ram);
}

static void test_string_fallback(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    memcpy(ram + 0x50000, "Apple Virtual Machine 1\0", 24); /* the string, but no tree magic anywhere */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL) == 1);
    hv_dt_fixup_poll();
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(!memmem(ram, size, "Apple Virtual Machine 1", 24));
    free(ram);
}

static void test_string_tree(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    uint32_t total = get32(blob + 4);
    memcpy(ram + 0x10004, blob, total); /* 4-byte aligned: neither the page nor the 16-byte scan sees it */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    hv_dt_fixup_poll(); /* the string anchor walks back to the magic and patches */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    free(ram);
}

/* Apple's ADT: nodes of {u32 prop_count, u32 child_count}, properties of
   {char name[32], u32 size, value}. No magic. (m1n1 adt.py.) */
static uint8_t adt[8192];
static uint32_t apos;
static void a_u32(uint32_t v) {
    adt[apos] = (uint8_t)v;
    adt[apos + 1] = (uint8_t)(v >> 8);
    adt[apos + 2] = (uint8_t)(v >> 16);
    adt[apos + 3] = (uint8_t)(v >> 24);
    apos += 4;
}
static void a_prop(const char *name, const char *value, uint32_t size) {
    memset(adt + apos, 0, 32);
    memcpy(adt + apos, name, strlen(name));
    apos += 32;
    a_u32(size);
    memcpy(adt + apos, value, size);
    apos += (size + 3) & ~3u;
}
static void build_adt(void) {
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(2); /* root: two properties */
    a_u32(1); /* one child */
    a_prop("model", "VirtualMac2,1\0", 14);
    a_prop("compatible", "VirtualMac2,1\0AppleVirtualPlatformARM\0", 38); /* must NOT change */
    a_u32(1); /* product child: one property */
    a_u32(0);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
}

static void test_adt(void) {
    build_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "iPhone 18 Pro Max", "iPhone19,7") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1); /* parses as an ADT, patches at once */
    CHECK(memmem(adt, apos, "iPhone19,7", 10));            /* model rewritten */
    CHECK(memmem(adt, apos, "iPhone 18 Pro Max", 17));     /* product-name rewritten */
    CHECK(!memmem(adt, apos, "Apple Virtual Machine 1", 23));
    CHECK(memmem(adt, apos, "VirtualMac2,1", 13));         /* compatible keeps it: driver matching safe */
    CHECK(memmem(adt, apos, "AppleVirtualPlatformARM", 23));
    int again = 0;
    CHECK(hv_dt_fixup_tree(0, apos) == 1);                 /* already held */
    (void)again;
}

/* /chosen/asmb as the boot's LocalPolicy leaves it: u32 bools and the 8-byte lp-stng the SIP write takes over
   (or an lp-sip0 already there, updated in place). The product child after chosen is only reachable when the whole
   modified asmb still parses, so a walk that reaches it proves the rewrite left the tree walkable. */
static uint32_t asmb_off; /* asmb's {prop_count, child_count}, for the count check */
static int asmb_no_sip1; /* the virtual Mac's tree: name, AAPL,phandle, the lp hashes, lp-hrlp — no lp-sip1 */
static void build_adt_asmb(uint32_t stng_size, uint32_t sip0_size) {
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1); /* root: model; two children */
    a_u32(2);
    a_prop("model", "VirtualMac2,1\0", 14);
    a_u32(1); /* chosen: its name; one child */
    a_u32(1);
    a_prop("name", "chosen\0", 7);
    asmb_off = apos;
    a_u32(3 + (stng_size ? 1 : 0) + (sip0_size ? 1 : 0)); /* asmb: name, lp-smb0, [lp-stng], [lp-sip0], lp-sip1 */
    a_u32(0);
    a_prop("name", "asmb\0", 5);
    a_prop("lp-smb0", "\1\0\0\0", 4); /* Reduced security: must stay as it is */
    if (stng_size) a_prop("lp-stng", "\1\0\0\0\0\0\0\0", stng_size);
    if (sip0_size) a_prop("lp-sip0", "\x77\0\0\0\0\0\0\0", sip0_size);
    if (asmb_no_sip1) a_prop("AAPL,phandle", "\1\0\0\0", 4); /* no lp-sip1; this is the 4-byte slot to take */
    else a_prop("lp-sip1", "\0\0\0\0", 4); /* must stay where it is */
    a_u32(1); /* product: product-name only */
    a_u32(0);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
}
static uint32_t get32le(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t get64le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* HV_SIP: the value goes into /chosen/asmb lp-sip0, taking over the 8-byte lp-stng slot (the size iBoot's own
   re-emission of the tree keeps); a second and a restored pass change nothing new. */
static void test_sip(void) {
    setenv("HV_HIDE_VMM", "0", 1);
    build_adt_asmb(8, 0);
    uint8_t original[sizeof adt];
    memcpy(original, adt, apos);
    uint8_t *stng = memmem(adt, apos, "lp-stng", 7);
    uint8_t *sip1 = memmem(adt, apos, "lp-sip1", 7);
    CHECK(stng && sip1);
    setenv("HV_SIP", "0x2", 1); /* CSR_ALLOW_UNRESTRICTED_FS (csr.h): the bits the kernel takes as-is */
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "iPhone 17 Pro", NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(get32le(adt + asmb_off) == 4);              /* the rename adds nothing */
    CHECK(memmem(adt, apos, "lp-stng", 7) == NULL);   /* the slot carries */
    uint8_t *sip0 = memmem(adt, apos, "lp-sip0", 7);  /* ...the property */
    CHECK(sip0 == stng);                              /* in place: the same header */
    if (!sip0) return;
    CHECK(sip0[32] == 8 && sip0[33] == 0 && sip0[34] == 0 && sip0[35] == 0);
    CHECK(get64le(sip0 + 36) == 2);
    CHECK(memmem(adt, apos, "lp-sip1", 7) == sip1);   /* nothing moved */
    CHECK(sip1[32] == 4 && get32le(sip1 + 36) == 0);
    CHECK(memmem(adt, apos, "iPhone 17 Pro", 13));    /* the walk did reach the product child after asmb */
    /* The final tree is re-patched every poll: a second pass changes nothing, and a restored tree is written again. */
    uint8_t done[sizeof adt];
    memcpy(done, adt, apos);
    hv_dt_fixup_poll();
    CHECK(memcmp(done, adt, apos) == 0);
    memcpy(adt, original, apos); /* iBoot (or the guest) puts the original property back */
    hv_dt_fixup_poll();
    uint8_t *again = memmem(adt, apos, "lp-sip0", 7);
    CHECK(get32le(adt + asmb_off) == 4 && again && get64le(again + 36) == 2);
    CHECK(memmem(adt, apos, "lp-stng", 7) == NULL);
    /* A fresh start walks the modified tree whole (hv_dt_fixup_tree refuses a tree the walk does not consume): the
       model rewrite below only happens if the tree, asmb included, still parses. */
    hv_dt_fixup_stop();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, "iPhone 19,2") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(memmem(adt, apos, "iPhone 19,2", 10) != NULL);
    hv_dt_fixup_stop();
    unsetenv("HV_SIP");
}

/* An lp-sip0 already in asmb (a configured Mac): updated in place, the lp-stng slot left as it is. */
static void test_sip_existing(void) {
    setenv("HV_HIDE_VMM", "0", 1);
    build_adt_asmb(8, 8);
    uint8_t *sip0 = memmem(adt, apos, "lp-sip0", 7);
    uint8_t *stng = memmem(adt, apos, "lp-stng", 7);
    CHECK(sip0 && stng && get64le(sip0 + 36) == 0x77 && get64le(stng + 36) == 1);
    setenv("HV_SIP", "0x800", 1);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(get32le(adt + asmb_off) == 5);
    CHECK(memmem(adt, apos, "lp-sip0", 7) == sip0);   /* in place */
    CHECK(get64le(sip0 + 36) == 0x800);
    CHECK(memmem(adt, apos, "lp-stng", 7) == stng);   /* untouched */
    CHECK(get64le(stng + 36) == 1);
    uint8_t *sip1 = memmem(adt, apos, "lp-sip1", 7);
    CHECK(sip1 && get32le(sip1 + 36) == 1);           /* 0x800 needs lp-sip1 for csr_bootstrap to keep it */
    uint8_t done[sizeof adt];
    memcpy(done, adt, apos);
    hv_dt_fixup_poll();
    CHECK(memcmp(done, adt, apos) == 0);
    hv_dt_fixup_stop();
    unsetenv("HV_SIP");
}

/* CSR_ALLOW_UNAUTHENTICATED_ROOT is synthesized from asmb lp-sip1 (a u32 bool): 0x800 alone is cleared by
   csr_bootstrap. Both properties are set, and a put-back lp-sip1 is repaired on the next poll. */
static void test_sip_unauthenticated_root(void) {
    setenv("HV_HIDE_VMM", "0", 1);
    build_adt_asmb(8, 0);
    setenv("HV_SIP", "0x800", 1);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    uint8_t *sip0 = memmem(adt, apos, "lp-sip0", 7);
    uint8_t *sip1 = memmem(adt, apos, "lp-sip1", 7);
    CHECK(sip0 && sip1);
    if (!sip0 || !sip1) return;
    CHECK(get64le(sip0 + 36) == 0x800);
    CHECK(get32le(sip1 + 36) == 1);
    uint8_t zero[4] = {0};
    memcpy(sip1 + 36, zero, 4); /* iBoot re-emits the model's false */
    hv_dt_fixup_poll();
    CHECK(get32le(sip1 + 36) == 1);
    CHECK(get64le(sip0 + 36) == 0x800);
    hv_dt_fixup_stop();
    unsetenv("HV_SIP");
}

/* The virtual Mac's asmb has no lp-sip1 (sipdump, lab 2026-12-11). With 0x800 asked for, csr_bootstrap would
   clear it; the 4-byte AAPL,phandle in asmb is taken over for lp-sip1, set to 1, and repaired after a put-back. */
static void test_sip_takeover(void) {
    setenv("HV_HIDE_VMM", "0", 1);
    asmb_no_sip1 = 1;
    build_adt_asmb(8, 0);
    setenv("HV_SIP", "0x800", 1);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    uint8_t *sip1 = memmem(adt, apos, "lp-sip1", 7);
    CHECK(sip1 != NULL);
    CHECK(memmem(adt, apos, "AAPL,phandle", 12) == NULL); /* the name changed, the size did not */
    if (!sip1) return;
    CHECK(get32le(sip1 + 32) == 4);
    CHECK(get32le(sip1 + 36) == 1);
    uint32_t zero = 0;
    memcpy(sip1 + 36, &zero, 4); /* iBoot re-emits the model's phandle value */
    hv_dt_fixup_poll();
    CHECK(get32le(sip1 + 36) == 1);
    hv_dt_fixup_stop();
    asmb_no_sip1 = 0;
    unsetenv("HV_SIP");
}

/* No 8-byte slot to carry it, or an lp-sip0 of the wrong size: leave the tree. */
static void test_sip_refused(void) {
    setenv("HV_HIDE_VMM", "0", 1);
    setenv("HV_SIP", "0x2", 1);
    for (int k = 0; k < 4; k++) {
        if (k == 0) build_adt_asmb(4, 0);       /* an lp-stng of another size */
        else if (k == 1) build_adt_asmb(0, 0);  /* no slot at all */
        else if (k == 2) build_adt_asmb(8, 4);  /* an lp-sip0 the kernel would panic on (it needs 8 bytes) */
        else { /* no /chosen/asmb at all */
            apos = 0;
            memset(adt, 0, sizeof adt);
            a_u32(1);
            a_u32(1);
            a_prop("model", "VirtualMac2,1\0", 14);
            a_u32(1);
            a_u32(0);
            a_prop("product-name", "Apple Virtual Machine 1\0", 24);
        }
        uint8_t original[sizeof adt];
        memcpy(original, adt, apos);
        CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1); /* the SIP want alone is work to do */
        CHECK(hv_dt_fixup_tree(0, apos) == 1);
        hv_dt_fixup_poll();
        CHECK(memcmp(original, adt, apos) == 0); /* nothing of the tree moved */
        hv_dt_fixup_stop();
    }
    /* Without HV_SIP and nothing else asked for, the tree is not even opened. */
    unsetenv("HV_SIP");
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 0);
    CHECK(hv_dt_fixup_tree(0, apos) == 0);
}

/* The way the lab's boot finds it: the scan spots boot_args' DeviceTreeP in RAM and the final ADT's SIP part is
   written through that path, without anyone calling hv_dt_fixup_tree directly. */
static void test_sip_scan(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    setenv("HV_HIDE_VMM", "0", 1);
    build_adt_asmb(8, 0);
    uint64_t adt_off = 0x10000;
    memcpy(ram + adt_off, adt, apos);
    uint64_t ba = 0x8000; /* 0x4000-aligned: where find_boot_args_tree looks */
    uint16_t *h = (uint16_t *)(ram + ba);
    h[0] = 3; /* boot_args revision, version */
    h[1] = 3;
    uint64_t *q = (uint64_t *)(ram + ba);
    q[1] = 0xfffffe0000000000ull; /* virt_base (q[1] >> 40 == 0xfffffe) */
    q[2] = 0;                     /* phys_base */
    q[3] = size;                  /* memory size */
    q[12] = q[1] + adt_off;       /* DeviceTreeP: the final tree's slid virtual address */
    q[13] = apos;                 /* its length */
    setenv("HV_SIP", "0x2", 1);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* one pass finds boot_args and writes the SIP value */
    uint8_t *sip0 = memmem(ram + adt_off, apos, "lp-sip0", 7);
    CHECK(get32le(ram + adt_off + asmb_off) == 4 && sip0 && get64le(sip0 + 36) == 2);
    CHECK(memmem(ram + adt_off, apos, "lp-stng", 7) == NULL);
    hv_dt_fixup_stop();
    unsetenv("HV_SIP");
    free(ram);
}

/* HV_BOOTARGS: the argument is appended to boot_args.CommandLine (an empty line gets it alone), an existing argument
   stays, a second poll adds nothing, and the kernel's copy — the same structure elsewhere, as arm_init makes — gets
   it too. iBoot rewriting the line is repaired. */
static void bootargs_struct(uint8_t *p, uint64_t memsize, const char *line) {
    memset(p, 0, 0x200);
    uint16_t *h = (uint16_t *)p;
    h[0] = 3; /* revision */
    h[1] = 3; /* version */
    uint64_t *q = (uint64_t *)p;
    q[1] = 0xfffffe0000000000ull; /* virtBase */
    q[2] = 0;                     /* physBase */
    q[3] = memsize;               /* memSize */
    q[4] = memsize;               /* topOfKernelData */
    q[12] = 0xfffffe0000100000ull; /* DeviceTreeP */
    q[13] = 0x1000;               /* DeviceTreeLength */
    strcpy((char *)p + 108, line);
}
static void test_bootargs(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    setenv("HV_HIDE_VMM", "0", 1);
    bootargs_struct(ram + 0x8000, size, "");
    bootargs_struct(ram + 0x12340, size, ""); /* 8-byte aligned, not 16 KB: only the kernel-copy scan sees it */
    setenv("HV_BOOTARGS", "amfi_get_out_of_my_way=1 amfi_allow_any_signature=1", 1);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 1);
    hv_dt_fixup_poll();
    CHECK(!strcmp((char *)ram + 0x8000 + 108, "amfi_get_out_of_my_way=1 amfi_allow_any_signature=1"));
    hv_dt_fixup_poll(); /* found, now the copy scan */
    CHECK(!strcmp((char *)ram + 0x12340 + 108, "amfi_get_out_of_my_way=1 amfi_allow_any_signature=1"));
    hv_dt_fixup_poll(); /* a value already there is not appended again */
    CHECK(!strcmp((char *)ram + 0x8000 + 108, "amfi_get_out_of_my_way=1 amfi_allow_any_signature=1"));
    /* An existing boot argument keeps its place; ours follows it, once. */
    hv_dt_fixup_stop();
    bootargs_struct(ram + 0x8000, size, "-v keeps=1");
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 1);
    hv_dt_fixup_poll();
    CHECK(!strcmp((char *)ram + 0x8000 + 108, "-v keeps=1 amfi_get_out_of_my_way=1 amfi_allow_any_signature=1"));
    hv_dt_fixup_poll();
    CHECK(!strcmp((char *)ram + 0x8000 + 108, "-v keeps=1 amfi_get_out_of_my_way=1 amfi_allow_any_signature=1"));
    /* iBoot puts its own line back: the next poll appends ours again. */
    strcpy((char *)ram + 0x8000 + 108, "-v keeps=1");
    hv_dt_fixup_poll();
    CHECK(!strcmp((char *)ram + 0x8000 + 108, "-v keeps=1 amfi_get_out_of_my_way=1 amfi_allow_any_signature=1"));
    hv_dt_fixup_stop();
    /* Without HV_BOOTARGS the structure is left alone. */
    unsetenv("HV_BOOTARGS");
    bootargs_struct(ram + 0x8000, size, "");
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 0);
    hv_dt_fixup_poll();
    CHECK(!strcmp((char *)ram + 0x8000 + 108, ""));
    free(ram);
}

static void test_vmm(void) {
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1); /* root: model, one child */
    a_u32(1);
    a_prop("model", "VirtualMac2,1\0", 14);
    a_u32(3); /* defaults: three properties */
    a_u32(0);
    a_prop("serial-device", "\1\0\0\0", 4);
    a_prop("vmm-present", "\1\0\0\0", 4);
    a_prop("force-sep-nonce", "\1\0\0\0", 4);
    uint8_t *vmm = memmem(adt, apos, "vmm-present", 11);
    CHECK(vmm != NULL);
    uint8_t *value = vmm + 36, *after = value + 40; /* force-sep-nonce's value */
    setenv("HV_HIDE_VMM", "60", 1);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1); /* the timer alone is work to do */
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(value[0] == 1);
    hv_dt_fixup_clear_vmm(); /* a slow cold boot can still be in launchd when the timer expires */
    CHECK(value[0] == 1);
    hv_dt_fixup_stop(); /* first GPU frame */
    hv_dt_fixup_clear_vmm();
    CHECK(value[0] == 0 && value[1] == 0);
    CHECK(value[-36 + 32] == 4);                                     /* size kept */
    CHECK(after[0] == 1 && value[-40] == 1);                         /* neighbours kept */
    CHECK(memmem(adt, apos, "VirtualMac2,1", 13));                   /* no model asked for: kept */
    /* A second boot starts over. Sleep can end the scan without a frame. */
    value[0] = 1;
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_stop_asleep();
    hv_dt_fixup_clear_vmm();
    CHECK(value[0] == 1);
    setenv("HV_HIDE_VMM", "0", 1);
}

/* Fresh anonymous RAM (as the Mac's is): the scan finds the tree and the string in the pages that hold them, both
   page-aligned and at an odd offset, and leaves the pages the host never handed out untouched. */
static void test_untouched(void) {
    uint64_t size = 8 << 20, page = 0x4000;
    uint8_t *ram = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(ram != MAP_FAILED);
    if (ram == MAP_FAILED) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    memcpy(ram + 0x300000, blob, get32(blob + 4));            /* page-aligned */
    memcpy(ram + 0x500000 + 0x2004, blob, get32(blob + 4));   /* found through its string */
    hv_dt_fixup_untouched_zero(1);
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    hv_dt_fixup_poll();
    CHECK(!memcmp(ram + 0x300000 + (memmem(blob, sizeof blob, "Apple Virtual Machine 1", 23) - (void *)blob), "iPhone 17 Pro", 13));
    CHECK(memmem(ram + 0x500000, 0x10000, "iPhone 17 Pro", 13));
    char vec[(8 << 20) / 0x4000];
    CHECK(mincore(ram, size, vec) == 0);
    int real = 0;
    for (uint64_t i = 0; i < size / page; i++) real += (vec[i] & (MINCORE_INCORE | MINCORE_PAGED_OUT)) != 0;
    CHECK(real <= 4); /* the two trees' pages; untouched pages stay untouched */
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 0);
    hv_dt_fixup_untouched_zero(0);
    munmap(ram, size);
}

/* The guest runs while the host walks its tree, so the header can change after it was checked. The walk takes its
   bounds from the checked snapshot: with every bound in the buffer wrecked afterwards it still patches both strings
   inside the real tree. The buffer is exactly the tree's size, so a read past it shows under a sanitizer. */

/* The rest of the identity (devices/platform.c) in the tree's own properties: a string where the
   firmware put a printable string, sixteen bytes where it put system-id, and nothing anywhere
   else -- a binary property of another size keeps its bytes, and a tree without them is untouched
   (the firmware of this guest may well not carry them; then only the config region and the
   product name say who the machine is). */
static void a_prop_bytes(const char *name, const uint8_t *value, uint32_t size) {
    memset(adt + apos, 0, 32);
    memcpy(adt + apos, name, strlen(name));
    apos += 32;
    a_u32(size);
    memcpy(adt + apos, value, size);
    apos += (size + 3) & ~3u;
}

/* A root carrying the identity properties the way iBoot's tree carries them, with a stock serial
   the firmware made up. */
static void build_identity_adt(void) {
    static const uint8_t stale[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(4); /* root: four properties */
    a_u32(1); /* one child */
    a_prop("serial-number", "C02XXXXXXXXX\0", 13);
    a_prop("mlb-serial-number", "C0212345678901234\0", 18);
    a_prop("model-number", "Z0000000000\0", 12);
    a_prop_bytes("system-id", stale, 16);
    a_u32(1);
    a_u32(0);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
}

static void test_identity_props(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x1234, mac, NULL);
    build_identity_adt();
    hv_dt_fixup_set_identity(&id);                                 /* before start: start takes it */
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1); /* the identity alone is a reason to scan */
    CHECK(hv_dt_fixup_tree(0, apos) == 1);                         /* took the tree */
    CHECK(memmem(adt, apos, id.serial, strlen(id.serial)));
    CHECK(memmem(adt, apos, id.mlb, 17));
    CHECK(memmem(adt, apos, id.model_number, 11)); /* the model number, where the tree had a slot */
    CHECK(memmem(adt, apos, id.uuid, 16));
    CHECK(!memmem(adt, apos, "C02XXXXXXXXX", 12));
    CHECK(!memmem(adt, apos, "C0212345678901234", 17));
    CHECK(!memmem(adt, apos, "Z0000000000", 11));
    CHECK(hv_dt_fixup_tree(0, apos) == 1);               /* held, and still this machine's */
    CHECK(memmem(adt, apos, id.serial, strlen(id.serial)));
    /* One shot: the next machine does not inherit this one's identity. */
    build_identity_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "iPhone 18 Pro Max", NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(memmem(adt, apos, "iPhone 18 Pro Max", 17)); /* the name still goes in */
    CHECK(memmem(adt, apos, "C02XXXXXXXXX", 12));     /* the stock serial stays */
    CHECK(memmem(adt, apos, "Z0000000000", 11));      /* and the stock model number */
    CHECK(!memmem(adt, apos, id.serial, strlen(id.serial)));
}

/* iBoot's serial-number as one machine's tree carried it: eight characters and then bytes the
   firmware never set, in a slot with room for a real serial -- what a guest printed as
   "C02D5T2M" followed by symbols. It is replaced; a slot too short for the value grows in the
   buffer boot_args publishes, so the guest reads the whole chosen serial. */
static void test_identity_short_serial(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    static const uint8_t stub[64] = {'C', '0', '2', 'D', '5', 'T', '2', 'M', 0x91, 0x24, 0x20, 0xc3, 0x9c, 0x21};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x5150, mac, NULL);
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(0);
    a_prop_bytes("serial-number", stub, sizeof stub);
    uint32_t len_off = apos - 64; /* the value's offset: 32 bytes of name, 4 of size, then the value */
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(adt[len_off - 4] == 64);                       /* the slot keeps its size (little-endian ADT) */
    CHECK(memcmp(adt + len_off, id.serial, strlen(id.serial)) == 0); /* the whole serial, not eight characters */
    for (uint32_t i = 13; i < 64; i++) CHECK(adt[len_off + i] == 0); /* and nothing after it */
    CHECK(!memmem(adt, apos, "C02D5T2M", 8));
    /* A slot too short for the chosen serial grows in the buffer boot_args published: the rest
       of the tree moves along, and the guest reads the whole serial instead of the firmware's
       eight characters and the next property's name. */
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(0);
    a_prop_bytes("serial-number", stub, 8);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, sizeof adt) == 1); /* the whole buffer is the room it may use */
    CHECK(adt[40] == 11);                        /* the property's size, now eleven bytes */
    CHECK(memcmp(adt + 44, id.serial, strlen(id.serial) + 1) == 0);
    CHECK(!memmem(adt, sizeof adt, "C02D5T2M", 8));
    /* Growing the slot moves the rest of the tree along: the properties after it still line up
       and are patched too. */
    static const uint8_t other[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(3);
    a_u32(0);
    a_prop_bytes("serial-number", stub, 8);
    a_prop("mlb-serial-number", "C0212345678901234\0", 18);
    a_prop_bytes("system-id", other, 16);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, sizeof adt) == 1);
    CHECK(memcmp(adt + 44, id.serial, strlen(id.serial) + 1) == 0);
    CHECK(memmem(adt, sizeof adt, id.mlb, strlen(id.mlb)));
    CHECK(memmem(adt, sizeof adt, id.uuid, 16));
}

static void build_tree_adt(void);

/* A tree whose product name is already the chosen one (iBoot on a Sonoma guest builds it that
   way) has no stock string to anchor on. Its serial-number property is the anchor. */
static void test_identity_by_serial_anchor(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x6161, mac, NULL);
    uint64_t size = 4 << 20, off = 0x1f004; /* neither page nor 16-byte aligned */
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_tree_adt();
    uint8_t *name = memmem(adt, apos, "Apple Virtual Machine 1", 22);
    CHECK(name != NULL);
    if (name) { /* the name is already the chosen one */
        memset(name, 0, 24);
        memcpy(name, "iMac", 5);
    }
    memcpy(ram + off, adt, apos);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* no stock name, no boot_args, no FDT magic: serial-number is the anchor */
    CHECK(memmem(ram, size, id.serial, strlen(id.serial)));
    CHECK(!memmem(ram, size, "C02XXXXXXXXX", 12));
    hv_dt_fixup_stop();
    free(ram);
}

static void test_identity_binary_slot(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    static const uint8_t other[8] = {9, 9, 9, 9, 9, 9, 9, 9};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x99, mac, NULL);
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(0);
    a_prop_bytes("system-id", other, 8); /* not sixteen bytes: not a UUID */
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(memcmp(adt + 44, other, 8) == 0); /* left alone: not a UUID */
}

/* The FDT walk gets the same three properties, by name at any depth. */
static void b_prop_bytes(const char *name, const uint8_t *value, uint32_t size) {
    uint32_t nameoff = strpos, nn = (uint32_t)strlen(name) + 1;
    memcpy(blob + stroff + strpos, name, nn);
    strpos += nn;
    last_len_off = spos + 4;
    put32(blob + spos, 3);
    put32(blob + spos + 4, size);
    put32(blob + spos + 8, nameoff);
    memcpy(blob + spos + 12, value, size);
    memset(blob + spos + 12 + size, 0, ((size + 3) & ~3u) - size);
    spos += 12 + ((size + 3) & ~3u);
}

static void b_vmapple_identity(const char *product_name) {
    static const uint8_t stale[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    b_reset();
    b_begin("");
    b_prop("model", "VirtualMac2,1");
    b_prop("serial-number", "C02XXXXXXXXX");          /* thirteen-byte slot */
    b_prop("mlb-serial-number", "C0212345678901234"); /* eighteen */
    b_prop("model-number", "Z0000000000");            /* twelve */
    b_prop_bytes("system-id", stale, 16);
    b_begin("product");
    b_prop("product-name", product_name);
    b_end();
    b_end();
    b_finish();
}

/* The FDT root model and /product/product-name are the profile's real values, not the stock ones:
   with an identity chosen, the chosen model must replace them too. Without one (this fork: a Mac
   that has not chosen an identity), only stock values are ever replaced. */
static void b_profile_tree(void) {
    b_reset();
    b_begin("");
    b_prop_slot("model", "Mac13,1", 14);
    b_begin("product");
    b_prop_slot("product-name", "Mac Studio", 24);
    b_end();
    b_end();
    b_finish();
}

static void test_fdt_chosen_over_profile(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x31337, mac, NULL);
    b_profile_tree();
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "MacBook Pro 14-inch", "Mac17,13") == 1);
    CHECK(hv_dt_fixup_tree(0, get32(blob + 4)) == 1);
    CHECK(memmem(blob, get32(blob + 4), "Mac13,1", 7));    /* no identity: a real value stays */
    CHECK(memmem(blob, get32(blob + 4), "Mac Studio", 10));
    b_profile_tree();
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "MacBook Pro 14-inch", "Mac17,13") == 1);
    CHECK(hv_dt_fixup_tree(0, get32(blob + 4)) == 1); /* the tree boot_args would name */
    CHECK(memmem(blob, get32(blob + 4), "Mac17,13", 8));
    CHECK(!memmem(blob, get32(blob + 4), "Mac13,1", 7));
    CHECK(memmem(blob, get32(blob + 4), "MacBook Pro 14-inch", 19));
    CHECK(!memmem(blob, get32(blob + 4), "Mac Studio", 10));
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0); /* a second pass changes nothing */
}

static void test_identity_fdt(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x777, mac, NULL);
    b_vmapple_identity("Apple Virtual Machine 1");
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 4); /* serial, board serial, model number, system-id */
    CHECK(memmem(blob, get32(blob + 4), id.serial, strlen(id.serial)));
    CHECK(memmem(blob, get32(blob + 4), id.mlb, 17));
    CHECK(memmem(blob, get32(blob + 4), id.model_number, 11));
    CHECK(memmem(blob, get32(blob + 4), id.uuid, 16));
    CHECK(!memmem(blob, get32(blob + 4), "C02XXXXXXXXX", 12));
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0); /* held */
}

/* A guest restart tears the machine down while the scan thread may still be reading RAM: stop() has to
   wait for it. The free below is what the restart SIGSEGV was made of, and a second machine has to be
   able to start on a fresh buffer afterwards. */
static void test_stop_waits_for_the_scan_thread(void) {
    uint64_t size = 8 << 20;
    for (int round = 0; round < 2; round++) {
        uint8_t *ram = calloc(1, size);
        CHECK(ram != NULL);
        if (!ram) return;
        CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL) == 1);
        hv_dt_fixup_run();
        usleep(5000); /* let it enter a pass over the buffer */
        hv_dt_fixup_stop();
        free(ram); /* the thread must no longer read it */
    }
}

/* A tree no boot_args names: macOS 27's installer and recovery stages kept an ADT the boot code did
   not point at, and only the product-name string was found (field log, 2026-12-09). The rest of the
   identity has to go in too, or the guest runs as a different Mac than the previous boot showed. */
static void build_tree_adt(void) {
    static const uint8_t stale[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(4); /* root: model, serial, board serial, system-id */
    a_u32(3); /* product, chosen, arm-io */
    a_prop("model", "VirtualMac2,1\0", 14);
    a_prop("serial-number", "C02XXXXXXXXX\0", 13);
    a_prop("mlb-serial-number", "C0212345678901234\0", 18);
    a_prop_bytes("system-id", stale, 16);
    a_u32(2);
    a_u32(0);
    a_prop("name", "product\0", 8);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
    a_u32(1);
    a_u32(0);
    a_prop("name", "chosen\0", 7);
    a_u32(2);
    a_u32(0);
    a_prop("name", "arm-io\0", 7);
    a_prop("compatible", "arm-io,vmapple1\0", 18);
}

/* The tree's model and product name are the ECID profile's real ones, not the stock strings: the
   chosen model must still replace them. A tree found by serial-number on 2026-12-09 kept Mac13,1 /
   Mac Studio while the picker said Mac17,13, because the walk only replaced the stock values. */
static void test_adt_chosen_over_profile(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x5151, mac, NULL);
    uint64_t size = 4 << 20, off = 0x2f008;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_tree_adt();
    uint8_t *model = memmem(adt, apos, "VirtualMac2,1", 12);
    uint8_t *name = memmem(adt, apos, "Apple Virtual Machine 1", 22);
    CHECK(model && name);
    if (!model || !name) { free(ram); return; }
    memset(model, 0, 14);
    memcpy(model, "Mac13,1", 7);
    memset(name, 0, 24);
    memcpy(name, "Mac Studio", 10);
    memcpy(ram + off, adt, apos);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Pro 14-inch", "Mac17,13") == 1);
    hv_dt_fixup_poll(); /* no stock name: serial-number anchors the tree */
    CHECK(memmem(ram, size, "Mac17,13", 8));
    CHECK(memmem(ram, size, "MacBook Pro 14-inch", 19));
    CHECK(!memmem(ram, size, "Mac13,1", 7));
    CHECK(!memmem(ram, size, "Mac Studio", 10));
    CHECK(memmem(ram, size, id.serial, strlen(id.serial)));
    hv_dt_fixup_stop();
    free(ram);
}

static void test_adt_by_string(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x3141, mac, NULL);
    uint64_t size = 4 << 20, off = 0x1f004; /* neither page nor 16-byte aligned: only the name finds it */
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_tree_adt();
    uint64_t len = apos;
    memcpy(ram + off, adt, len);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, "Mac mini", "Macmini9,1") == 1);
    hv_dt_fixup_poll(); /* no boot_args and no magic: the name anchor has to reach the whole tree */
    CHECK(memmem(ram, size, "Mac mini", 8));
    CHECK(memmem(ram, size, "Macmini9,1", 10));
    CHECK(memmem(ram, size, id.serial, strlen(id.serial)));
    CHECK(memmem(ram, size, id.mlb, strlen(id.mlb)));
    CHECK(memmem(ram, size, id.uuid, 16));
    CHECK(!memmem(ram, size, "C02XXXXXXXXX", 12));
    CHECK(!memmem(ram, size, "C0212345678901234", 17));
    CHECK(!memmem(ram, size, "VirtualMac2,1", 12)); /* the model went in with the rest */
    CHECK(ram[off + len] == 0);                     /* values only: the tree did not grow */
    hv_dt_fixup_stop();
    free(ram);
}

/* The guest keeps running while the host walks its tree, so the header can
   change after it was checked. The walk must take its bounds from the header it
   validated, never from a second read: corrupt every bound in the buffer after
   the snapshot and the walk still finds both strings inside the real tree. The
   buffer is exactly the tree's size, so an address sanitizer run catches any
   read past it. */
static void test_header_snapshot(void) {
    uint32_t len_off = 0;
    b_vmapple("Apple Virtual Machine 1", &len_off);
    uint32_t total = get32(blob + 4);
    uint8_t *t = malloc(total);
    CHECK(t != NULL);
    if (!t) return;
    memcpy(t, blob, total);
    CHECK(hv_dt_fixup_start(t, total, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    HvDtbHeader h;
    CHECK(hv_dtb_header(t, total, &h) == 1);
    put32(t + 4, 0xffffffff);  /* totalsize */
    put32(t + 8, 0xfffffff0);  /* struct offset */
    put32(t + 12, 0xfffffff0); /* strings offset */
    put32(t + 32, 0xfffffff0); /* strings size */
    put32(t + 36, 0xfffffff0); /* struct size */
    CHECK(hv_dt_fixup_walk(t, &h) == 2);
    CHECK(memcmp(t + len_off + 8, "iPhone 17 Pro\0", 14) == 0);
    CHECK(memmem(t, total, "iPhone18,1", 10) != NULL);
    CHECK(hv_dt_fixup_blob(t, total) == 0); /* the wrecked header itself is refused */
    free(t);
    hv_dt_fixup_stop();
}

/* A name the walk compares must end inside the strings block: "model" as the block's last bytes with no NUL after it
   is not "model". */
static void test_name_at_block_end(void) {
    b_reset();
    b_begin("");
    b_prop("model", "VirtualMac2,1");
    b_end();
    b_finish();
    put32(blob + 32, get32(blob + 32) - 1); /* the strings block now ends before the NUL of "model" */
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, NULL, "iPhone18,1") == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);
    CHECK(memmem(blob, sizeof blob, "VirtualMac2,1", 13) != NULL);
    hv_dt_fixup_stop();
}

/* The same race with a real second thread: one thread keeps rewriting the
   header's bounds while the other patches the tree over and over. */
static uint8_t *race_tree;
static atomic_int race_done;
static void *race_flipper(void *arg) {
    (void)arg;
    uint32_t good_struct = get32(race_tree + 36), good_strings = get32(race_tree + 12);
    for (unsigned i = 0; !atomic_load(&race_done); i++) {
        put32(race_tree + 36, i & 1 ? 0xfffffff0 : good_struct);
        put32(race_tree + 12, i & 2 ? 0xfffffff0 : good_strings);
    }
    put32(race_tree + 36, good_struct);
    put32(race_tree + 12, good_strings);
    return NULL;
}
static void test_header_race(void) {
    b_vmapple("Apple Virtual Machine 1", NULL);
    uint32_t total = get32(blob + 4);
    race_tree = malloc(total);
    CHECK(race_tree != NULL);
    if (!race_tree) return;
    memcpy(race_tree, blob, total);
    CHECK(hv_dt_fixup_start(race_tree, total, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    atomic_store(&race_done, 0);
    pthread_t t;
    CHECK(pthread_create(&t, NULL, race_flipper, NULL) == 0);
    for (int i = 0; i < 200000; i++) (void)hv_dt_fixup_blob(race_tree, total);
    atomic_store(&race_done, 1);
    pthread_join(t, NULL);
    CHECK(memmem(race_tree, total, "iPhone 17 Pro", 13)); /* it still did its job between flips */
    free(race_tree);
}

static double secs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* The scan thread reads and writes guest RAM, so it must be gone before that RAM is, also when no GPU frame came to
   stop it and while it waits to clear vmm-present. RAM with no tree keeps the scan busy; joining still comes back
   at once, and a new start waits for the old scan before it reuses the state. */
static void test_scan_thread_lifetime(void) {
    uint64_t size = 64ull << 20;
    uint8_t *ram1 = calloc(1, size), *ram2 = calloc(1, size);
    CHECK(ram1 && ram2);
    if (!ram1 || !ram2) { free(ram1); free(ram2); return; }
    CHECK(hv_dt_fixup_start(ram1, size, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    hv_dt_fixup_run();
    usleep(30000);
    double t0 = secs();
    CHECK(hv_dt_fixup_pause() == 1);
    CHECK(secs() - t0 < 0.5);
    hv_dt_fixup_run();
    usleep(10000);
    t0 = secs();
    hv_dt_fixup_join();
    CHECK(secs() - t0 < 0.5);
    free(ram1); /* nothing reads it now */
    setenv("HV_HIDE_VMM", "60", 1);
    CHECK(hv_dt_fixup_start(ram2, size, 0, "iPhone 17 Pro", NULL) == 1);
    hv_dt_fixup_run();
    usleep(10000);
    hv_dt_fixup_stop(); /* the GPU drew: the scan ends, the thread waits on to clear vmm-present */
    usleep(300000);     /* into a long nap */
    t0 = secs();
    CHECK(hv_dt_fixup_pause() == 1);
    CHECK(secs() - t0 < 0.1);
    hv_dt_fixup_run();
    t0 = secs();
    hv_dt_fixup_join();
    CHECK(secs() - t0 < 0.1); /* the nap ends on the signal */
    CHECK(hv_dt_fixup_start(ram2, size, 0, "iPhone 17 Pro", NULL) == 1);
    hv_dt_fixup_run();
    usleep(10000);
    CHECK(hv_dt_fixup_start(ram2, size, 0, "iPhone 17 Pro", "iPhone18,1") == 1); /* joins the running scan first */
    hv_dt_fixup_run();
    hv_dt_fixup_join();
    hv_dt_fixup_join(); /* twice is harmless */
    setenv("HV_HIDE_VMM", "0", 1);
    free(ram2);
}

int main(void) {
    setenv("HV_HIDE_VMM", "0", 1); /* the identity tests: nothing else to do */
    setenv("HV_NO_SLEEP_DT", "1", 1); /* the sleep fixup is the exception, in test_sleep_disabled */
    setenv("HV_SIP_DT", "1", 1); /* the SIP tests cover the lab device-tree write; the app uses the live variable */
    test_vmm();
    test_sleep_disabled();
    test_identity_props();
    test_identity_short_serial();
    test_identity_by_serial_anchor();
    test_identity_binary_slot();
    test_identity_fdt();
    test_fdt_chosen_over_profile();
    test_both();
    test_name_only();
    test_too_long();
    test_other_tree();
    test_garbage();
    test_scan();
    test_oversized_slot();
    test_final_tree();
    test_stop_asleep();
    test_string_fallback();
    test_header_snapshot();
    test_name_at_block_end();
    test_scan_thread_lifetime();
    test_string_tree();
    test_adt();
    test_sip();
    test_sip_existing();
    test_sip_refused();
    test_sip_scan();
    test_sip_unauthenticated_root();
    test_sip_takeover();
    test_bootargs();
    test_untouched();
    test_adt_by_string();
    test_adt_chosen_over_profile();
    test_stop_waits_for_the_scan_thread();
    test_header_race();
    if (failures) fprintf(stderr, "test_dt_fixup: %d failure%s\n", failures, failures == 1 ? "" : "s");
    else printf("test_dt_fixup: all pass\n");
    return failures ? 1 : 0;
}
