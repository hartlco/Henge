/* devices/pvg_hash.h: the change detector that decides whether a surface the
   guest shares through an IOSurface is copied. A change it misses is a frame
   the display never shows, so every byte has to move the hash -- including the
   ones inside a 64-byte block and the ones past the last whole block. */
#include "pvg_hash.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static uint8_t buf[512];

static void fill(uint8_t seed) {
    for (size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)(i * 7 + seed);
}

/* 64 bytes: one whole block, so a hash that samples 8 of every 64 sees only [0..8). */
static void block_of_one(uint8_t seed) {
    for (size_t i = 0; i < 64; i++) buf[i] = (uint8_t)(i * 5 + seed);
}

static void test_identical(void) {
    fill(3);
    CHECK(hv_pvg_hash_bytes(buf, 512) == hv_pvg_hash_bytes(buf, 512));
    uint8_t copy[512];
    memcpy(copy, buf, sizeof copy);
    CHECK(hv_pvg_hash_bytes(buf, 512) == hv_pvg_hash_bytes(copy, 512));
}

/* The bug this file exists for: with the old sampler a change in the middle of a
   64-byte block left the hash alone, so the frame was never copied. */
static void test_change_inside_a_block(void) {
    block_of_one(0);
    uint64_t before = hv_pvg_hash_bytes(buf, 64);
    for (size_t i = 8; i < 64; i++) {
        buf[i] ^= 0x40;
        CHECK(hv_pvg_hash_bytes(buf, 64) != before);
        buf[i] ^= 0x40;
    }
    CHECK(hv_pvg_hash_bytes(buf, 64) == before);
}

/* Every byte of the buffer, one at a time, must move the hash. */
static void test_every_byte_counts(void) {
    fill(11);
    uint64_t before = hv_pvg_hash_bytes(buf, sizeof buf);
    for (size_t i = 0; i < sizeof buf; i++) {
        buf[i] ^= 0x01;
        if (hv_pvg_hash_bytes(buf, sizeof buf) == before) fprintf(stderr, "byte %zu is invisible to the hash\n", i);
        CHECK(hv_pvg_hash_bytes(buf, sizeof buf) != before);
        buf[i] ^= 0x01;
    }
    CHECK(hv_pvg_hash_bytes(buf, sizeof buf) == before);
}

/* Lengths that are not a multiple of 64: the tail past the last whole block is
   read too, and a tail cannot be confused with a longer one that pads to it. */
static void test_tail(void) {
    fill(29);
    for (size_t len = 1; len <= 137; len++) {
        uint64_t before = hv_pvg_hash_bytes(buf, len);
        buf[len - 1] ^= 0x80;
        if (hv_pvg_hash_bytes(buf, len) == before) fprintf(stderr, "last byte of %zu is invisible\n", len);
        CHECK(hv_pvg_hash_bytes(buf, len) != before);
        buf[len - 1] ^= 0x80;
        CHECK(hv_pvg_hash_bytes(buf, len) == before);
    }
}

static void test_lengths_differ(void) {
    fill(41);
    for (size_t len = 0; len < 200; len++)
        for (size_t other = len + 1; other <= 200; other++)
            CHECK(hv_pvg_hash_bytes(buf, len) != hv_pvg_hash_bytes(buf, other));
}

static void test_empty(void) {
    CHECK(hv_pvg_hash_bytes(buf, 0) == hv_pvg_hash_bytes(buf, 0));
    CHECK(hv_pvg_hash_bytes(buf, 0) != hv_pvg_hash_bytes(buf, 1));
}

/* A page-sized surface of zeroes is what an idle video plane looks like; two
   different stills must not hash alike, and neither may hash to the "never seen"
   0 that plane_hash starts at. */
static void test_surface_sized(void) {
    static uint8_t page[16384];
    memset(page, 0, sizeof page);
    CHECK(hv_pvg_hash_bytes(page, sizeof page) != 0);
    uint64_t zeroed = hv_pvg_hash_bytes(page, sizeof page);
    for (size_t i = 0; i < sizeof page; i += 4096) {
        page[i] = 0xff;
        CHECK(hv_pvg_hash_bytes(page, sizeof page) != zeroed);
        page[i] = 0;
    }
}

int main(void) {
    test_identical();
    test_change_inside_a_block();
    test_every_byte_counts();
    test_tail();
    test_lengths_differ();
    test_empty();
    test_surface_sized();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_pvg_hash: ok\n");
    return 0;
}
