/* A normal Mac client of zlib's streaming API. Use raw deflate for ZIP and
   wrapped deflate for document streams. Include stream setup and teardown
   in each time, but keep input generation and verification outside it. */
#include <CommonCrypto/CommonDigest.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
enum { CHUNK = 32768, N = 2 * 1024 * 1024, CAP = 2 * N };

static unsigned run(int encode, int window, Bytef *src, unsigned len, Bytef *dst) {
    z_stream s = {0};
    int rc = encode ? deflateInit2(&s, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window, 8, Z_DEFAULT_STRATEGY)
                    : inflateInit2(&s, window);
    CHECK(rc == Z_OK);
    s.next_in = src;
    s.next_out = dst;
    unsigned submitted = 0;
    for (;;) {
        if (!s.avail_in && submitted < len) {
            s.avail_in = len - submitted < CHUNK ? len - submitted : CHUNK;
            submitted += s.avail_in;
        }
        CHECK(s.total_out < CAP);
        s.avail_out = CAP - s.total_out < CHUNK ? (unsigned)(CAP - s.total_out) : CHUNK;
        rc = encode ? deflate(&s, submitted == len ? Z_FINISH : Z_NO_FLUSH) : inflate(&s, Z_NO_FLUSH);
        if (rc == Z_STREAM_END) break;
        CHECK(rc == Z_OK);
    }
    CHECK(s.total_in == len);
    unsigned produced = (unsigned)s.total_out;
    rc = encode ? deflateEnd(&s) : inflateEnd(&s);
    CHECK(rc == Z_OK);
    return produced;
}

static double ms(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e6; }

static void bench(const char *label, int window, Bytef *input, int rounds) {
    Bytef *compressed = malloc(CAP), *decoded = malloc(CAP);
    CHECK(compressed && decoded);
    for (int i = 0; i <= rounds; i++) {
        double start = ms();
        unsigned len = run(1, window, input, N, compressed);
        double mid = ms();
        unsigned n = run(0, window, compressed, len, decoded);
        double end = ms();
        CHECK(n == N && !memcmp(input, decoded, N));
        unsigned char digest[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(compressed, len, digest);
        if (i) {
            printf("stream %s %d %.4f %.4f %u ", label, i, mid - start, end - mid, len);
            for (size_t j = 0; j < sizeof digest; j++) printf("%02x", digest[j]);
            putchar('\n');
        }
    }
    free(compressed);
    free(decoded);
}

int main(int argc, char **argv) {
    int rounds = argc == 2 ? atoi(argv[1]) : 5;
    CHECK(rounds >= 1 && rounds <= 100);
    Bytef *input = malloc(N);
    CHECK(input);
    for (unsigned i = 0; i < N / 128; i++) {
        unsigned char *line = input + 128 * i;
        int n = snprintf((char *)line, 128, "%06u group=%03u /projects/notes-%u/entry-%u.txt status=200 bytes=%u",
                         i, i % 253, i % 47, i % 337, i * 117 % 33121);
        CHECK(n > 0 && n < 128);
        memset(line + n, ' ', 127 - n);
        line[127] = '\n';
    }
    bench("records", -MAX_WBITS, input, rounds);
    for (unsigned i = 0; i < N; i++) {
        unsigned x = i % 1024, y = i / 1024;
        input[i] = (uint8_t)((x / 7) ^ (y / 5) ^ ((x * y) >> 10));
    }
    bench("raster", MAX_WBITS, input, rounds);
    free(input);
    return 0;
}
