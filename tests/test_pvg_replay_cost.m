/* What one submit costs the replay, with no guest and no image: stand a machine
   up, hand-build execs and time them. An exec is 24 bytes -- {op|skip, size,
   stamp, task, nres, nbuf} -- so the fixed cost of the path (dispatch to the
   worker, a Metal command buffer, the commit, the wait for the GPU) is what a
   task with no resources and no command list spends, and that is the floor a
   real frame pays per submit on top of whatever it actually draws.

   The device accumulates its own split of every exec into encoding and waiting
   for the GPU and prints it every 2000 (devices/pvg_metal.m), so the run also
   prints where the time goes rather than trusting the wall clock alone.

   As a regression test it fails if a submit costs more than SUBMIT_BUDGET_US;
   3.6 us is what an A18 Pro measures, and the budget is set well above that so
   a slower machine does not fail it — it is there to catch the path becoming
   synchronous with the GPU, or a commit per resource, not to police cycles.

   Usage: test_pvg_replay_cost [submits]   (default 20000) */
#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>
#include "pvg_lite.h"
#include "vmapple.h"
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* 3.6 us measured on an A18 Pro; the guard is loose on purpose (see above). */
#define SUBMIT_BUDGET_US 20.0

static HvMachine machine;
static HvCpu cpus[2];
static HvVmapple board;

static double now_seconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    uint32_t n = argc > 1 ? (uint32_t)atoi(argv[1]) : 20000;
    if (n < 4000) n = 4000; /* the device prints its split every 2000 execs */
    alarm(120);

    HvCfgParams cfg = {.nr_cpus = 2};
    if (hv_machine_init(&machine, 4 << 20) ||
        hv_vmapple_create(&board, &machine, cpus, 64 << 20, NULL, NULL, &cfg, NULL)) {
        fprintf(stderr, "machine or board failed\n");
        return 1;
    }
    hv_vmapple_reset_cpu(&board);
    HvPvgMetal *metal = hv_pvg_metal_create(board.pvg);
    if (!metal) {
        fprintf(stderr, "Metal replay unavailable\n");
        return 1;
    }
    CAMetalLayer *layer = [CAMetalLayer layer];
    hv_pvg_metal_set_layer(metal, (__bridge void *)layer);

    printf("submits %u, task 0, no resources, no command list\n", n);
    fflush(stdout);
    double t0 = now_seconds();
    for (uint32_t i = 0; i < n; i++) {
        uint32_t *cmd = calloc(6, sizeof *cmd);
        if (!cmd) return 1;
        cmd[0] = 0x43; /* exec, no barrier words */
        cmd[1] = 24;
        cmd[2] = i + 1; /* stamp */
        hv_pvg_metal_submit(metal, board.pvg, 0, cmd, 24);
    }
    double submitted = now_seconds();
    /* The worker is asynchronous: quiesce waits for the queue to drain and for
       every committed command buffer to complete on the GPU. */
    hv_pvg_metal_quiesce(metal);
    double drained = now_seconds();
    hv_pvg_metal_set_layer(metal, NULL);
    hv_pvg_metal_destroy(metal);
    hv_vmapple_destroy(&board);
    hv_machine_free(&machine);

    double per = (drained - t0) / n * 1e6;
    printf("submitting: %.2f us each (%.0f submits/s)\n", (submitted - t0) / n * 1e6, n / (submitted - t0));
    printf("drained end to end: %.2f us each (%.0f submits/s)\n", per, 1e6 / per);
    printf("worker and GPU: %.2f us each\n", (drained - submitted) / n * 1e6);
    if (per > SUBMIT_BUDGET_US) {
        fprintf(stderr, "FAIL: %.2f us per submit, over the %.1f us budget\n", per, SUBMIT_BUDGET_US);
        return 1;
    }
    return 0;
}
