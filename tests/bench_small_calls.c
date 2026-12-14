/* Hot guest calls. No bridge or buffer copying. Check the destination after
   timing each batch. Run the same executable on the host and in the guest. */
#include <Accelerate/Accelerate.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

enum { Limit = 8192 };
static float in[Limit], out[Limit];
static uint8_t rgba[4*Limit], bgra[4*Limit];

#define MEASURE(label, operation) do { \
    for (int r = -1; r < 7; r++) { \
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); \
        for (int j = 0; j < runs; j++) { \
            operation; \
            __asm__ volatile("" ::: "memory"); \
        } \
        uint64_t ns = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start; \
        if (r >= 0) printf("%s %d %d %d %llu\n", label, n, r, runs, ns); \
    } \
} while (0)

int main(void) {
    for (int i = 0; i < Limit; i++) in[i] = (float)(i % 251) / 256;
    for (int i = 0; i < 4*Limit; i++) rgba[i] = (uint8_t)(i*137);
    const float a = 1.5f, b = 0.125f;
    const uint8_t map[] = {2, 1, 0, 3};
    const int sizes[] = {4, 8, 16, 32, 64, 128, 256, 512, 1024, 1536, 2048, 4096, Limit};
    for (unsigned s = 0; s < sizeof sizes / sizeof *sizes; s++) {
        int n = sizes[s], runs = 2000 + 1000000 / n;
        MEASURE("vsmsa", vDSP_vsmsa(in, 1, &a, &b, out, 1, n));
        for (int i = 0; i < n; i++) if (out[i] != in[i] * a + b) return 1;
        MEASURE("vsmul", vDSP_vsmul(in, 1, &a, out, 1, n));
        for (int i = 0; i < n; i++) if (out[i] != in[i] * a) return 2;
        vImage_Buffer src = {rgba, 1, n, 4*n}, dst = {bgra, 1, n, 4*n};
        MEASURE("permute", if (vImagePermuteChannels_ARGB8888(&src, &dst, map, kvImageDoNotTile)) return 3);
        for (int i = 0; i < n; i++)
            for (int c = 0; c < 4; c++) if (bgra[4*i+c] != rgba[4*i+map[c]]) return 4;
    }
    puts("verified");
    return 0;
}
