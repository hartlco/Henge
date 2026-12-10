#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "pvg_lite.h"
#include "vmapple.h"
#include <assert.h>
#include <stdlib.h>
#include <unistd.h>

/* Saved pipelines across sessions, with real Metal: compute pipelines made from source go through the replay's own
   lookup, add and save (pipelineState:descriptor:error:, saveArchive:), a session being one replay from create to
   destroy. Checks that a full set of files makes room by dropping its smallest (the new one if that is smallest) instead
   of saving nothing more or dropping big files for a few stray pipelines, that what a dropped file held is compiled and
   saved again, and that files which serve none of a session's first 1000 pipelines (another macOS's) all go. In a
   folder of its own (HV_PVG_ARCHIVE_DIR). */

@interface NSObject (HvReplayArchive)
- (id)pipelineState:(uint32_t)tag descriptor:(id)descriptor error:(NSError **)err;
- (void)saveArchive:(BOOL)wait;
@end

enum { KERNELS = 1600, FILES = 48, STALE = 1000 };
static HvMachine machine;
static HvCpu cpus[2];
static HvVmapple board;
static id<MTLLibrary> library;
static NSString *dir;
static int failures;

#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static int files_on_disk(void) {
    int n = 0;
    for (NSString *f in [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil]) n += [f hasSuffix:@".bin"];
    return n;
}

/* One session: hit and compiled counts of what body asked for. */
typedef struct { uint64_t hit, compiled; double hit_ms; } Counts;
static Counts session(void (^body)(id r)) {
    __block Counts c = {0};
    @autoreleasepool {
        HvCfgParams cfg = {.nr_cpus = 2};
        if (hv_machine_init(&machine, 4 << 20) || hv_vmapple_create(&board, &machine, cpus, 64 << 20, NULL, NULL, &cfg, NULL)) abort();
        hv_vmapple_reset_cpu(&board);
        HvPvgMetal *metal = hv_pvg_metal_create(board.pvg);
        if (!metal) { fprintf(stderr, "Metal replay unavailable; archive test cannot run\n"); exit(1); }
        id r = (__bridge id)metal;
        dispatch_queue_t worker = [r valueForKey:@"worker"];
        dispatch_sync(worker, ^{
            uint64_t h0 = [[r valueForKey:@"pipes_hit"] unsignedLongLongValue], c0 = [[r valueForKey:@"pipes_compiled"] unsignedLongLongValue];
            body(r);
            c.hit = [[r valueForKey:@"pipes_hit"] unsignedLongLongValue] - h0;
            c.compiled = [[r valueForKey:@"pipes_compiled"] unsignedLongLongValue] - c0;
            c.hit_ms = c.hit ? [[r valueForKey:@"hit_ms"] doubleValue] / (double)[[r valueForKey:@"pipes_hit"] unsignedLongLongValue] : 0;
        });
        hv_pvg_metal_destroy(metal); /* saves what is left */
        hv_vmapple_destroy(&board);
        hv_machine_free(&machine);
    }
    return c;
}

static void ask(id r, int k) {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = [library newFunctionWithName:[NSString stringWithFormat:@"k%d", k]];
    NSError *err = nil;
    id state = [r pipelineState:0xb descriptor:d error:&err];
    if (!state) { fprintf(stderr, "kernel %d: %s\n", k, err.localizedDescription.UTF8String); abort(); }
}

/* Kernels lo..hi-1, saving a file after every `per` of them (0: only at the end of the session). */
static void ask_range(id r, int lo, int hi, int per) {
    for (int k = lo; k < hi; k++) {
        ask(r, k);
        if (per && (k - lo + 1) % per == 0) [r saveArchive:YES];
    }
}

int main(void) {
    alarm(600);
    dir = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"henge-pipelines-%d", getpid()]];
    [NSFileManager.defaultManager removeItemAtPath:dir error:nil];
    setenv("HV_PVG_ARCHIVE_DIR", dir.fileSystemRepresentation, 1);
    NSMutableString *src = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\n"];
    for (int k = 0; k < KERNELS; k++)
        [src appendFormat:@"kernel void k%d(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i * %du + %du; }\n", k, k + 3, k * 7 + 1];
    NSError *err = nil;
    library = [MTLCreateSystemDefaultDevice() newLibraryWithSource:src options:nil error:&err];
    if (!library) { fprintf(stderr, "library: %s\n", err.localizedDescription.UTF8String); return 1; }

    /* 1: ten big files of 20 (k0..k199). 2: all of them come back from the files. */
    Counts c = session(^(id r) { ask_range(r, 0, 200, 20); });
    CHECK(c.compiled == 200 && c.hit == 0, "first session: %llu compiled, %llu hit", c.compiled, c.hit);
    CHECK(files_on_disk() == 10, "%d files after the first session", files_on_disk());
    c = session(^(id r) { ask_range(r, 0, 200, 0); });
    CHECK(c.hit == 200 && c.compiled == 0, "second session: %llu hit, %llu compiled", c.hit, c.compiled);

    /* 3: 38 small files of 5 (k200..k389) make 48. Two more big ones (k390..k429) push out the two oldest small ones
       (k200..k204, k205..k209), not the oldest big ones; then a file of 2 (k430, k431), smaller than every saved
       file, is the one that goes. */
    c = session(^(id r) {
        ask_range(r, 200, 390, 5);
        ask_range(r, 390, 430, 20);
        ask_range(r, 430, 432, 2);
    });
    CHECK(c.compiled == 232 && c.hit == 0, "third session: %llu compiled, %llu hit", c.compiled, c.hit);
    CHECK(files_on_disk() == FILES, "%d files after the third session, not %d", files_on_disk(), FILES);

    /* 4: the big files all stay (k0, k390), and the small ones after the two dropped (k210); k200, k205 and k430 went
       and are compiled again. Their file of 3 at the end is smaller than every saved one, so it goes too. Lookups among
       48 files. */
    c = session(^(id r) { ask(r, 0); ask(r, 390); ask(r, 210); ask(r, 200); ask(r, 205); ask(r, 430); });
    CHECK(c.hit == 3 && c.compiled == 3, "fourth session: %llu hit (k0, k390, k210), %llu compiled (k200, k205, k430)", c.hit, c.compiled);
    CHECK(files_on_disk() == FILES, "%d files after the fourth session, not %d", files_on_disk(), FILES);
    printf("a pipeline from %d saved files: %.2f ms\n", FILES, c.hit_ms);

    /* 5: another macOS: 1000 new pipelines and none from the files, so the files earlier sessions saved all go. */
    c = session(^(id r) { ask_range(r, 500, 500 + STALE + 100, 0); });
    CHECK(c.compiled == STALE + 100 && c.hit == 0, "fifth session: %llu compiled, %llu hit", c.compiled, c.hit);
    CHECK(files_on_disk() == 3, "%d files after the fifth session: two bursts of 400 and the last 300", files_on_disk());

    /* 6: this macOS's pipelines come back; the old ones are gone. */
    c = session(^(id r) { ask_range(r, 500, 500 + STALE + 100, 0); ask(r, 0); });
    CHECK(c.hit == STALE + 100 && c.compiled == 1, "sixth session: %llu hit, %llu compiled (k0)", c.hit, c.compiled);

    [NSFileManager.defaultManager removeItemAtPath:dir error:nil];
    if (failures) { printf("saved pipelines: %d failures\n", failures); return 1; }
    printf("saved pipelines: 6 sessions, the smallest of %d files makes room, a set from another macOS goes after %d misses\n", FILES, STALE);
    return 0;
}
