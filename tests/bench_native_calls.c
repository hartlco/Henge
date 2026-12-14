/* A normal macOS libz client. Run this same executable in both arms. */
#include <CommonCrypto/CommonDigest.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

enum { PAGE = 16384, SIZE = 256 * 1024, MAX_PASSES = 2048 };

static void identify(void) {
    uintptr_t pc = (uintptr_t)uncompress;
    uintptr_t offset = pc & (PAGE - 1);
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256((const void *)(pc - offset), PAGE, hash);
    printf("uncompress +%04lx sha256 ", (unsigned long)offset);
    for (size_t i = 0; i < sizeof hash; i++) printf("%02x", hash[i]);
    puts("");
}

static double ms(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e6;
}

static int order(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int measure(const Bytef *p, uInt size, int rounds, Bytef *encoded, Bytef *decoded) {
    uLong bound = compressBound(size), n = bound;
    if (compress2(encoded, &n, p, size, Z_BEST_SPEED) != Z_OK) return 1;
    /* Check returned sizes, contents and the byte beyond the output. */
    memset(decoded, 0x5a, size + 1);
    uLong len = size + 1;
    if (uncompress(decoded, &len, encoded, n) != Z_OK || len != size ||
        memcmp(decoded, p, size) || decoded[size] != 0x5a) return 1;

    double times[MAX_PASSES];
    int passes = 2097152 / size;
    if (passes > MAX_PASSES) passes = MAX_PASSES;
    for (int r = -1; r < rounds; r++) {
        double start = ms();
        for (int i = 0; i < passes; i++) {
            len = size;
            double begin = ms();
            int rc = uncompress(decoded, &len, encoded, n);
            times[i] = ms() - begin;
            if (rc != Z_OK || len != size) return 1;
        }
        double elapsed = ms() - start;
        if (memcmp(decoded, p, size) || decoded[size] != 0x5a) return 1;
        qsort(times, passes, sizeof *times, order);
        if (r >= 0) printf("uncompress %u %d %d %.3f %08lx %.3f\n", size, passes, r,
                            elapsed, crc32(0, decoded, size), times[(passes * 95 - 1) / 100] * 1000);
    }
    /* Force both error paths with a valid stream. They must use the guest
       library, including the bytes it produces before reporting an error. */
    len = size - 1;
    memset(decoded, 0, size);
    if (uncompress(decoded, &len, encoded, n) != Z_BUF_ERROR ||
        len != size - 1 || memcmp(decoded, p, size - 1) || decoded[size - 1]) return 1;
    encoded[n - 1] ^= 1;
    len = size;
    memset(decoded, 0, size);
    if (uncompress(decoded, &len, encoded, n) != Z_DATA_ERROR ||
        len != size || memcmp(decoded, p, size)) return 1;
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--identify")) {
        identify();
        return 0;
    }
    int rounds = argc == 2 ? atoi(argv[1]) : 5;
    if (rounds < 1 || argc > 2) return 1;
    Bytef *data = malloc(SIZE), *encoded = malloc(compressBound(SIZE) + 17), *decoded = malloc(SIZE + 32);
    if (!data || !encoded || !decoded) return 1;
    uint32_t state = 0xcafe;
    for (int i = 0; i < SIZE; i++) {
        state = state * 1664525u + 1013904223u;
        data[i] = (i & 1024) ? state >> 24 : i >> 4;
    }
    puts("operation bytes passes round ms checksum p95_us");
    const uInt sizes[] = {256, 1024, 4096, 16384, 32768, 65536, 131072, SIZE};
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++)
        if (measure(data, sizes[i], rounds, encoded + 17, decoded + 13)) {
            fprintf(stderr, "mismatch at %u bytes\n", sizes[i]);
            return 2;
        }
    for (int r = -1; r < rounds; r++) {
        uLong crc = 0;
        double start = ms();
        for (int i = 0; i < 128; i++) crc = crc32(crc, data, SIZE);
        double elapsed = ms() - start;
        if (r >= 0) printf("crc32 %d 128 %d %.3f %08lx -\n", SIZE, r, elapsed, crc);
        start = ms();
        for (int i = 0; i < 16; i++) {
            uLong n = compressBound(32768), len = 32768;
            if (compress2(encoded, &n, data, 32768, Z_BEST_SPEED) != Z_OK ||
                uncompress(decoded, &len, encoded, n) != Z_OK || len != 32768) return 3;
        }
        elapsed = ms() - start;
        if (memcmp(decoded, data, 32768)) return 3;
        if (r >= 0) printf("roundtrip 32768 16 %d %.3f %08lx -\n", r, elapsed, crc32(0, decoded, 32768));
    }
    free(decoded);
    free(encoded);
    free(data);
    return 0;
}
