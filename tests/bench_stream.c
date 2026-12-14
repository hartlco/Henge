/* A standalone macOS client. Run the same binary inside both guests, or
   in one guest before and after changing HV_STREAM_LOOPS. No Henge APIs. */
#include <Accelerate/Accelerate.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <zlib.h>

static double ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * (double)tb.numer / tb.denom / 1e6;
}

static void __attribute__((noinline)) brighten(uint8_t *restrict out, const uint8_t *restrict in, size_t n) {
    for (size_t i = 0; i < n; i++) out[i] = in[i] > 217 ? 255 : in[i] + 38;
}

static void __attribute__((noinline)) linear(float *restrict out, const float *restrict in, size_t n, float m, float b) {
    for (size_t i = 0; i < n; i++) out[i] = in[i] * m + b;
}

/* Warm up once, then time fixed amounts of work. Hash the output separately.
   The compiler barrier keeps every pass even though they share a destination. */
#define TIME(name, passes, len, operation) do { \
    for (int r = -1; r < rounds; r++) { \
        double start = ms(); \
        for (int j = 0; j < (passes) * repeats; j++) { \
            operation; \
            __asm__ volatile("" ::: "memory"); \
        } \
        double elapsed = ms() - start; \
        if (r >= 0) printf("%s %zu %d %d %.3f %08x\n", name, bytes, (passes) * repeats, r, elapsed, \
                           (unsigned)crc32(0, out, (uInt)(len))); \
    } \
} while (0)

static int measure(size_t w, size_t h, int repeats, int rounds) {
    size_t n = w * h, bytes = n * 4, alloc = (bytes + 16383) & ~(size_t)16383;
    /* Keep relative placement identical across processes. Test a deliberate
       collision separately so one unlucky allocation cannot skew a batch. */
    uint8_t *in = aligned_alloc(16384, 3 * alloc);
    if (!in) return 1;
    uint8_t *out = in + alloc;
    float *f = (float *)(in + 2 * alloc);
    uint32_t seed = 12345678;
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1664525u + 1013904223u;
        memcpy(in + i * 4, &seed, 4);
        f[i] = (float)(seed >> 16) / 65536.f;
    }
    const float mul = 1.321f, bias = 0.213f;
    vImage_Buffer fi = {f, h, w, w * 4}, gray = {out, h, w, w};
    vImage_Buffer rgba = {in, h, w, w * 4}, bgra = {out, h, w, w * 4};
    const uint8_t order[4] = {2, 1, 0, 3};
    TIME("copy", 16, bytes, memcpy(out, in, bytes));
    TIME("unaligned", 16, bytes, memcpy(out + 13, in, bytes - 13));
    TIME("brightness", 16, bytes, brighten(out, in, bytes));
    TIME("linear", 16, bytes, linear((float *)out, f, n, mul, bias));
    TIME("vDSP", 16, bytes, vDSP_vsmsa(f, 1, &mul, &bias, (float *)out, 1, n));
    TIME("convert", 12, n, if (vImageConvert_PlanarFtoPlanar8(&fi, &gray, 1, 0, kvImageDoNotTile)) return 2);
    TIME("permute", 12, bytes, if (vImagePermuteChannels_ARGB8888(&rgba, &bgra, order, kvImageDoNotTile)) return 3);
    free(in);
    return 0;
}

static int collision(int rounds) {
    size_t bytes = 1 << 20, distance = 256 << 20;
    uint8_t *map = mmap(NULL, distance + bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (map == MAP_FAILED) return 1;
    float *f = (float *)map;
    uint8_t *out = map + distance;
    int repeats = 1;
    const float mul = 1.321f, bias = 0.213f;
    for (size_t i = 0; i < bytes / 4; i++) f[i] = (float)(i % 65536) / 65536.f;
    TIME("vDSP-conflict", 6, bytes, vDSP_vsmsa(f, 1, &mul, &bias, (float *)out, 1, bytes / 4));
    return munmap(map, distance + bytes) != 0;
}

int main(int argc, char **argv) {
    int rounds = argc == 2 ? atoi(argv[1]) : 5;
    if (rounds <= 0 || argc > 2) return 1;
    puts("operation bytes passes round ms crc32");
    return measure(64, 64, 2700, rounds) || measure(256, 128, 320, rounds) ||
           measure(512, 512, 44, rounds) || measure(4000, 3000, 1, rounds) || collision(rounds);
}
