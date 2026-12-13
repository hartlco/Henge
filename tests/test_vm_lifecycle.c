#include "henge-vm.h"
#include "henge-ios-jit.h"
#include "install.h"
#include "jit_region.h"
#include "vm.h"

#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Real native bridge and device workers; only the debugger allocation and
   unused installer entry point are replaced. No Apple ROM or disk needed. */
static HvJitRegion jit;
static HengeDualMapping mapping;
static int failures;
static _Atomic int reader_done;
HengeDualMapping *henge_ios_jit_get_mapping(void) { return &mapping; }
void hv_prof_ios_start(void) {}
int hv_install_start(HvVirtioUsb *usb, const char *ipsw, const char *work, uint64_t ecid,
                     HvInstallProgress progress, void *user) {
    (void)usb; (void)ipsw; (void)work; (void)ecid; (void)progress; (void)user;
    return -1;
}
static void check(const char *what, int ok) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); failures++; }
}
static int fds(void) {
    int n = 0;
    for (int i = 0; i < 2048; i++) if (fcntl(i, F_GETFD) != -1) n++;
    return n;
}
static unsigned threads(void) {
    thread_act_array_t list;
    mach_msg_type_number_t n;
    if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS) return 0;
    for (unsigned i = 0; i < n; i++) mach_port_deallocate(mach_task_self(), list[i]);
    vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof *list);
    return n;
}
/* Mach can still list an exiting worker for a moment, including after failed creation.
   Require the same baseline on every teardown, with the same bounded wait. */
static int workers_gone(unsigned baseline) {
    unsigned n = threads();
    for (int i = 0; i < 1000 && n > baseline; i++) {
        usleep(1000);
        n = threads();
    }
    if (n != baseline) fprintf(stderr, "expected %u threads, saw %u\n", baseline, n);
    return n == baseline;
}
static unsigned dead_ports(void) {
    mach_port_name_array_t names;
    mach_port_type_array_t types;
    mach_msg_type_number_t n, nt;
    if (mach_port_names(mach_task_self(), &names, &n, &types, &nt) != KERN_SUCCESS) exit(1);
    unsigned dead = 0;
    for (unsigned i = 0; i < nt; i++) if (types[i] & MACH_PORT_TYPE_DEAD_NAME) dead++;
    vm_deallocate(mach_task_self(), (vm_address_t)names, n * sizeof *names);
    vm_deallocate(mach_task_self(), (vm_address_t)types, nt * sizeof *types);
    return dead;
}
static void write_file(const char *path, const void *data, size_t bytes) {
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (fd < 0 || (data && write(fd, data, bytes) != (ssize_t)bytes) || ftruncate(fd, bytes)) exit(1);
    close(fd);
}
static void *read_ui(void *unused) {
    (void)unused;
    while (!atomic_load(&reader_done)) {
        uint8_t image[16];
        int x, y, width, height, stride;
        const uint8_t *pixels;
        henge_vm_snapshot(image, 2, 2);
        henge_vm_pointer(&x, &y);
        henge_vm_cpus_on();
        henge_vm_gpu_frames();
        henge_vm_balloon(-1);
        henge_vm_set_display_layer(NULL);
        if (!henge_vm_boot_display(&pixels, &width, &height, &stride)) henge_vm_free_display(pixels);
        usleep(500);
    }
    return NULL;
}
int main(void) {
    alarm(60);
    char dir[] = "/tmp/henge-lifecycle-XXXXXX", rom[256], disk[256], aux[256], ram[256], error[256];
    if (!mkdtemp(dir) || hv_jit_region_open(&jit, 8 << 20)) return 1;
    snprintf(rom, sizeof rom, "%s/rom", dir);
    snprintf(disk, sizeof disk, "%s/disk", dir);
    snprintf(aux, sizeof aux, "%s/aux", dir);
    snprintf(ram, sizeof ram, "%s/ram", dir);
    setenv("HV_RAM_FILE", ram, 1);
    setenv("HV_RAM_NO_LEDGER", "1", 1);
    setenv("HV_BALLOON", "0", 1);
    /* The hardware video device starts CoreMedia's process-wide decoder threads, which stay after the Mac: the
       system's, not a machine's workers, so they would fail the thread counts below. */
    setenv("HV_VT", "0", 1);
    write_file(disk, NULL, 1 << 20);
    write_file(aux, NULL, 1 << 20);
    mapping = (HengeDualMapping){.rx_addr = (uint8_t *)jit.base,
        .rw_addr = (uint8_t *)jit.base + jit.rw_diff, .size = jit.capacity * 4};
    pthread_t reader;
    if (pthread_create(&reader, NULL, read_ui, NULL)) return 1;
    /* Warm the process-wide pointer queue before counting worker threads. */
    hv_vm_mouse_move(0, 0);
    usleep(100000);
    int initial_fds = fds();
    unsigned initial_threads = threads();
    unsigned initial_dead_ports = dead_ports();
    /* Missing ROM fails after disks, RAM and device workers were created. */
    for (int i = 0; i < 3; i++) {
        check("failed boot reports an error", henge_vm_boot(rom, disk, aux, 1, 0, 64, 4, error, sizeof error) != 0);
        check("failed boot allows retry", henge_vm_state() == 0 && henge_vm_can_start());
        check("failed boot closes files", fds() == initial_fds);
        check("failed boot joins workers", workers_gone(initial_threads));
    }
    for (int i = 0; i < 12; i++) {
        int outcome = i % 3 == 2 ? HENGE_VM_OUTCOME_HOST_STOP : i % 3 == 1 ? HENGE_VM_OUTCOME_RESTART : HENGE_VM_OUTCOME_SHUTDOWN;
        uint32_t code[] = {outcome == HENGE_VM_OUTCOME_RESTART ? 0xd2800120 : 0xd2800100, 0xf2b08000, 0xd4000002};
        if (outcome == HENGE_VM_OUTCOME_HOST_STOP) code[0] = 0x14000000;
        write_file(rom, code, sizeof code);
        int rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 4, error, sizeof error);
        if (rc) fprintf(stderr, "boot %d: %s\n", i, error);
        check("boot succeeds without restarting app", rc == 0);
        if (rc) break;
        if (outcome == HENGE_VM_OUTCOME_HOST_STOP) {
            henge_vm_mouse_button(0, 1);
            henge_vm_mouse_button(1, 1);
            henge_vm_mouse_move(5, 7);
            henge_vm_mouse_button(1, 0);
            henge_vm_stop();
        }
        for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
        check("terminal state is published after cleanup", henge_vm_state() == 2);
        if (henge_vm_state() != 2) exit(1);
        check("power outcome preserved", henge_vm_exit_outcome() == outcome);
        check("start is available again", henge_vm_can_start());
        check("new generation", henge_vm_generation() == (uint64_t)i + 1);
        check("RAM released", hv_vm_board()->ram == NULL);
        check("RAM file closed", hv_vm_board()->ram_fd == -1);
        check("balloon released", hv_vm_board()->balloon == NULL);
        check("translation metadata released", hv_vm_machine()->blocks == NULL && hv_vm_machine()->jit.base == NULL);
        check("borrowed JIT mapping retained", mapping.rx_addr == (uint8_t *)jit.base);
        check("no disk or network descriptor leak", fds() == initial_fds);
        /* The last CPU thread can still be returning from its callback. Every boot also starts the device-tree scan
           (it waits about a minute to clear vmm-present), which reads guest RAM: it must be gone with the machine. */
        check("no CPU, disk, network or device-tree scan worker leak", workers_gone(initial_threads));
        check("no leaked CPU thread ports", dead_ports() == initial_dead_ports);
    }
    /* A Mac given an identity starts the device-tree scan thread, which reads
       guest RAM. Stopped before its GPU ever draws, the scan must still be
       joined before the RAM goes, so no thread outlives the machine. */
    {
        uint32_t spin[] = {0x14000000}; /* b . */
        write_file(rom, spin, sizeof spin);
        henge_vm_set_identity(NULL, "iPhone 17 Pro", "iPhone18,1");
        int rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error);
        if (rc) fprintf(stderr, "identity boot: %s\n", error);
        check("identity boot succeeds", rc == 0);
        usleep(30000);
        henge_vm_stop();
        for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
        check("identity Mac stops", henge_vm_state() == 2);
        check("identity Mac releases RAM", hv_vm_board()->ram == NULL);
        check("no device-tree scan thread outlives the machine", workers_gone(initial_threads));
        henge_vm_set_identity(NULL, NULL, NULL);
    }
    /* The same with a chosen Mac identity and Apple Account compatibility (the translator's compat hook). */
    {
        uint32_t spin[] = {0x14000000}; /* b . */
        write_file(rom, spin, sizeof spin);
        henge_vm_set_hardware_identity("Apple M1", "Mac mini", "Macmini9,1", "J274AP", "", "", "");
        henge_vm_set_account_compat(1);
        int rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error);
        if (rc) fprintf(stderr, "Mac identity boot: %s\n", error);
        check("Mac identity boot succeeds", rc == 0);
        usleep(30000);
        henge_vm_stop();
        for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
        check("Mac identity Mac stops", henge_vm_state() == 2);
        check("no thread outlives the Mac identity machine", workers_gone(initial_threads));
        henge_vm_set_account_compat(0);
        henge_vm_set_identity(NULL, NULL, NULL);
    }
    /* A real SYSTEM_SUSPEND, then input wakes the same machine at the spin loop. */
    {
        uint32_t suspend[] = {0x10000081, 0xd28001c0, 0xf2b08000, 0xd4000002, 0x14000000}; /* adr x1, .+16; PSCI; b . */
        write_file(rom, suspend, sizeof suspend);
        check("sleep boot", henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error) == 0);
        uint64_t generation = henge_vm_generation();
        for (int n = 0; n < 3000 && !henge_vm_sleeping(); n++) usleep(1000);
        check("guest asleep", henge_vm_sleeping() && henge_vm_state() == 1);
        check("cannot pause sleeping CPUs", hv_vm_pause() != 0 && henge_vm_pause(error, sizeof error) != 0);
        char snap[300];
        snprintf(snap, sizeof snap, "%s/sleep.hsnap", dir);
        check("ordinary Pause cannot race the sleep monitor", henge_vm_suspend(snap, "test", error, sizeof error) != 0 && access(snap, F_OK) != 0);
        uint64_t serial = henge_vm_input_serial();
        henge_vm_key_hid(4, 1);
        for (int n = 0; n < 3000 && henge_vm_sleeping(); n++) usleep(1000);
        check("key woke same guest", !henge_vm_sleeping() && henge_vm_state() == 1 && henge_vm_generation() == generation);
        henge_vm_key_hid(4, 0);
        henge_vm_key(30, 1);
        henge_vm_key(30, 0);
        henge_vm_mouse_move(1, 0);
        henge_vm_mouse_scroll(0, 1);
        henge_vm_pointer_at(0.5, 0.5);
        henge_vm_touch(1, 0, 50, 50, 1);
        henge_vm_touch(1, 2, 0, 0, 2);
        check("all input counts", henge_vm_input_serial() == serial + 9);
        usleep(300000); /* the engine's own nudge after resume */
        check("resume nudge is not user input", henge_vm_input_serial() == serial + 9);
        henge_vm_stop();
        for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
        check("woken Mac stops", henge_vm_state() == 2);
    }
    /* A guest sleep has a different restart address from a Pause. Store 42 before
       SYSTEM_SUSPEND, spin if it ever returns, and store 99 only at the wake entry. */
    {
        uint32_t suspend[] = {
            0xd2ae0001, 0xd2800542, 0xf9000022, /* mov x1, #0x70000000; mov x2, #42; str x2, [x1] */
            0x100000a1, 0xd28001c0, 0xf2b08000, 0xd4000002, 0x14000000, /* adr x1, .+20; PSCI; b . */
            0xd2ae0001, 0xd2800c62, 0xf9000422, 0x14000000  /* write 99 to RAM + 8; b . */
        };
        write_file(rom, suspend, sizeof suspend);
        char snap[300], part[310], unavailable[300];
        snprintf(snap, sizeof snap, "%s/sleep.hsnap", dir);
        snprintf(part, sizeof part, "%s.part", snap);
        snprintf(unavailable, sizeof unavailable, "%s/missing/sleep.hsnap", dir);
        enum { relaunch, failed_wake, in_place, interrupt, failed_write };
        for (int mode = relaunch; mode <= failed_write; mode++) {
            if (mode == failed_wake && geteuid() == 0) continue;
            int rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error);
            check("sleep recovery boot", rc == 0);
            if (rc) break;
            uint64_t generation = henge_vm_generation();
            henge_vm_set_sleep_save(mode == failed_write ? unavailable : snap, "sleep");
            for (int n = 0; n < 3000 && !henge_vm_sleeping(); n++) usleep(1000);
            check("sleeping Mac still belongs to the running session", henge_vm_sleeping() && henge_vm_state() == 1);
            if (mode != interrupt) {
                for (int n = 0; n < 5000 && henge_vm_sleep_save_status() == 1; n++) usleep(1000);
                if (mode == failed_write)
                    check("write failure leaves the Mac asleep in memory", henge_vm_sleep_save_status() == -1 && henge_vm_sleeping());
                else
                    check("sleep publishes a complete file", henge_vm_sleep_save_status() == 2 &&
                          henge_vm_saved_ok(snap, "sleep", NULL, NULL) == 0 && access(part, F_OK) != 0);
            }
            if (mode == relaunch || mode == failed_wake) {
                if (mode == failed_wake) {
                    check("deny removing the sleeping Mac's save", chmod(dir, 0500) == 0);
                    henge_vm_key_hid(4, 1);
                    for (int n = 0; n < 3000 && henge_vm_sleeping(); n++) usleep(100);
                    check("background Pause cannot wait on a failed wake", henge_vm_pause(error, sizeof error) != 0);
                } else henge_vm_stop();
                for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
                if (mode == failed_wake) {
                    check("allow retrying the failed live wake", chmod(dir, 0700) == 0);
                    check("failed wake reports a recoverable stop", henge_vm_exit_outcome() == HENGE_VM_OUTCOME_ERROR);
                }
                check("stopping an asleep Mac releases RAM and keeps its save", henge_vm_state() == 2 &&
                      hv_vm_board()->ram == NULL && henge_vm_saved_ok(snap, "sleep", NULL, NULL) == 0);
            }
            if (mode == relaunch) {
                rc = henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "other", error, sizeof error);
                check("sleep identity mismatch preserves the file", rc != 0 && henge_vm_saved_ok(snap, "sleep", NULL, NULL) == 0);
                /* Damage only the sleep record. The header and trailer still pass preflight. */
                int fd = open(snap, O_RDWR);
                uint32_t header_bytes = 0;
                char tag[4];
                if (fd < 0 || pread(fd, &header_bytes, 4, 12) != 4 || pread(fd, tag, 4, header_bytes) != 4 ||
                    memcmp(tag, "SLEP", 4) || pwrite(fd, "BAD!", 4, header_bytes) != 4) return 1;
                rc = henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "sleep", error, sizeof error);
                check("bad wake record cannot run or lose the save", rc != 0 && strstr(error, "wake address") &&
                      henge_vm_can_start() && access(snap, F_OK) == 0);
                if (pwrite(fd, tag, 4, header_bytes) != 4) return 1;
                close(fd);
            }
            if (mode == relaunch || mode == failed_wake) {
                rc = henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "sleep", error, sizeof error);
                if (rc) fprintf(stderr, "sleep resume: %s\n", error);
                check("relaunch restores a new machine", rc == 0 && henge_vm_generation() == generation + 1);
                if (rc) break;
            } else {
                henge_vm_key_hid(4, 1);
                for (int n = 0; n < 3000 && henge_vm_sleeping(); n++) usleep(1000);
                check("input wakes the same machine", !henge_vm_sleeping() && henge_vm_generation() == generation);
            }
            volatile uint64_t *markers = (volatile uint64_t *)hv_vm_board()->ram;
            for (int n = 0; markers && n < 3000 && markers[1] != 99; n++) usleep(1000);
            check("RAM survives and the guest runs its wake entry", markers && markers[0] == 42 && markers[1] == 99);
            check("no stale save follows a wake", henge_vm_sleep_save_status() == 0 && access(snap, F_OK) != 0 && access(part, F_OK) != 0);
            henge_vm_stop();
            for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
            check("recovered Mac stops", henge_vm_state() == 2);
        }
    }
    /* Instant resume: a counter in RAM goes on from where it was saved, in this machine and in a new one. */
    {
        char snap[300];
        snprintf(snap, sizeof snap, "%s/state.hsnap", dir);
        /* movz x1, #0x7000, lsl 16; loop: ldr x2, [x1]; add x2, x2, #1; str x2, [x1]; b loop */
        uint32_t code[] = {0xd2ae0001, 0xf9400022, 0x91000442, 0xf9000022, 0x17fffffd};
        write_file(rom, code, sizeof code);
        int rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error);
        check("resume test boots with sound by default", rc == 0 && hv_vm_board()->snd != NULL);
        usleep(50000);
        rc = henge_vm_suspend(snap, "test", error, sizeof error);
        if (rc) fprintf(stderr, "suspend: %s\n", error);
        check("suspend saves", rc == 0 && henge_vm_state() == 4 && access(snap, F_OK) == 0);
        volatile uint64_t *count = (volatile uint64_t *)hv_vm_board()->ram;
        uint64_t c1 = *count;
        usleep(20000);
        check("paused: the counter stands still", c1 > 0 && *count == c1);
        check("continue runs it on", henge_vm_continue() == 0 && henge_vm_state() == 1);
        check("continue consumes its save", access(snap, F_OK) != 0);
        for (int n = 0; n < 1000 && *count == c1; n++) usleep(1000);
        check("continued: the counter moves", *count > c1);
        rc = henge_vm_suspend(snap, "test", error, sizeof error);
        uint64_t c2 = *count;
        check("second suspend saves", rc == 0 && c2 > c1);
        if (geteuid() != 0) {
            check("deny removing the in-memory Mac's save", chmod(dir, 0500) == 0);
            check("failed continue cannot run past the save", henge_vm_continue() != 0 && henge_vm_can_start());
            check("allow the save to be retried", chmod(dir, 0700) == 0);
        } else henge_vm_stop();
        check("a paused Mac stops", henge_vm_state() == 2 && hv_vm_board()->ram == NULL);
        uint64_t bytes = 0;
        uint64_t ram_mb = 0;
        int cpus = 0;
        check("preflight reports actual RAM and CPU count", henge_vm_saved_requirements(snap, &ram_mb, &cpus) == 0 &&
              ram_mb == 64 && cpus == 2);
        check("the save is whole", henge_vm_saved_ok(snap, "test", &bytes, NULL) == 0 && bytes > 0);
        check("another ident is refused", henge_vm_saved_ok(snap, "other", NULL, NULL) != 0);
        rc = henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "other", error, sizeof error);
        check("resume with another ident fails and leaves it startable", rc != 0 && henge_vm_can_start());
        check("wrong settings preserve the file", henge_vm_saved_ok(snap, "test", NULL, NULL) == 0);
        if (geteuid() != 0) {
            check("deny reading after preflight", chmod(snap, 0000) == 0);
            rc = henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "test", error, sizeof error);
            check("transient read failure leaves the save", rc != 0 && chmod(snap, 0600) == 0);
            check("deny removal after loading", chmod(dir, 0500) == 0);
            rc = henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "test", error, sizeof error);
            check("no guest runs if the file cannot be consumed", rc != 0 && henge_vm_can_start() &&
                  strstr(error, "remove the save") && henge_vm_saved_ok(snap, "test", NULL, NULL) == 0);
            check("allow removal again", chmod(dir, 0700) == 0);
        }
        rc = henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "test", error, sizeof error);
        check("retry uses the original counter and consumes the save", rc == 0 && access(snap, F_OK) != 0 &&
              *(volatile uint64_t *)hv_vm_board()->ram >= c2);
        henge_vm_stop();
        for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
        /* Save again without the sound card, then resume with the same hardware. */
        henge_vm_set_sound_device(0);
        rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error);
        check("soundless boot keeps the keyboard, mouse and USB controller", rc == 0 && !hv_vm_board()->snd &&
              hv_vm_board()->keyboard && hv_vm_board()->mouse && hv_vm_board()->usb);
        /* Two sparse chunks, one compressible and one filled with incompressible data. */
        enum { page = 0x4000, span = 5 * page };
        uint8_t *pattern = calloc(2, span);
        if (!pattern) exit(1);
        memset(pattern + page, 0x41, 2 * page);
        memset(pattern + 4 * page, 0x73, page);
        arc4random_buf(pattern + span + page, 2 * page);
        arc4random_buf(pattern + span + 4 * page, page);
        memcpy(hv_vm_board()->ram + (8u << 20), pattern, span);
        memcpy(hv_vm_board()->ram + (12u << 20), pattern + span, span);
        usleep(30000);
        rc |= henge_vm_suspend(snap, "test", error, sizeof error);
        c2 = *(volatile uint64_t *)hv_vm_board()->ram;
        henge_vm_stop();
        rc |= henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "test", error, sizeof error);
        if (rc) fprintf(stderr, "resume: %s\n", error);
        check("resume starts the saved Mac without sound", rc == 0 && henge_vm_state() == 1 && !hv_vm_board()->snd);
        check("resume restores sparse pages and their gaps",
              !memcmp(hv_vm_board()->ram + (8u << 20), pattern, span) &&
              !memcmp(hv_vm_board()->ram + (12u << 20), pattern + span, span));
        free(pattern);
        check("the file is used once", access(snap, F_OK) != 0);
        count = (volatile uint64_t *)hv_vm_board()->ram;
        check("resumed: the counter is where it was", *count >= c2);
        for (int n = 0; n < 1000 && *count == c2; n++) usleep(1000);
        check("resumed: the counter moves on", *count > c2);
        henge_vm_stop();
        for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
        check("resumed Mac stops", henge_vm_state() == 2);
        henge_vm_set_sound_device(1);
        /* A disk written after the save: the saved Mac must not come back over it. */
        rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error);
        check("the next cold boot can restore the sound card", rc == 0 && hv_vm_board()->snd != NULL);
        usleep(30000);
        rc |= henge_vm_suspend(snap, "test", error, sizeof error);
        henge_vm_stop();
        int dfd = open(disk, O_WRONLY);
        check("disk changed", dfd >= 0 && pwrite(dfd, "x", 1, 4096) == 1);
        if (dfd >= 0) close(dfd);
        check("save before the disk changes", rc == 0);
        rc = henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "test", error, sizeof error);
        check("a changed disk refuses the saved Mac", rc != 0 && strstr(error, "disk has changed") != NULL);
        check("a rejected save needs explicit discard", access(snap, F_OK) == 0);
        check("refused, it can start from cold", henge_vm_state() == 0 && henge_vm_can_start());
        unlink(snap);
        /* A later build whose device no longer offers what the Mac's driver agreed to (here the network device's send
           checksums, F_CSUM, turned off) refuses the saved Mac; one that offers the same resumes it. */
        rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error);
        check("feature test boots with a network device", rc == 0 && hv_vm_board()->net != NULL);
        if (hv_vm_board()->net) hv_vm_board()->net->vio.driver_features |= 1; /* as if the driver took F_CSUM */
        usleep(30000);
        rc = henge_vm_suspend(snap, "test", error, sizeof error);
        henge_vm_stop();
        check("save with the network device's checksums agreed", rc == 0);
        check("another ident is told apart", henge_vm_saved_ok(snap, "other", NULL, NULL) == -2);
        setenv("HV_NET_NO_OFFLOAD", "1", 1);
        rc = henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "test", error, sizeof error);
        unsetenv("HV_NET_NO_OFFLOAD");
        if (rc) fprintf(stderr, "(expected) resume: %s\n", error);
        check("a device that dropped a feature the driver uses refuses the saved Mac",
              rc != 0 && strstr(error, "changed the Mac's network device") != NULL);
        check("refused for its hardware, it can start from cold", henge_vm_state() == 0 && henge_vm_can_start());
        rc = henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "test", error, sizeof error);
        if (rc) fprintf(stderr, "resume: %s\n", error);
        check("the same features resume", rc == 0 && henge_vm_state() == 1);
        henge_vm_stop();
        for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
        unlink(snap);
        /* A device there now but not when it was saved (the lab's battery): refused, and said so. */
        rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error);
        check("battery test boots without a battery", rc == 0 && hv_vm_board()->power == NULL);
        usleep(30000);
        rc = henge_vm_suspend(snap, "test", error, sizeof error);
        henge_vm_stop();
        setenv("HV_BATTERY", "80", 1);
        rc |= henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "test", error, sizeof error);
        unsetenv("HV_BATTERY");
        if (rc) fprintf(stderr, "(expected) resume: %s\n", error);
        check("a device there only now refuses the saved Mac",
              rc != 0 && strstr(error, "saved without the battery device it has now") != NULL);
        check("refused for a device, it can start from cold", henge_vm_state() == 0 && henge_vm_can_start());
        unlink(snap);
    }
    hv_vm_destroy();
    atomic_store(&reader_done, 1);
    pthread_join(reader, NULL);
    hv_jit_region_close(&jit);
    unlink(rom); unlink(disk); unlink(aux); rmdir(dir);
    printf("VM lifecycle: power cycles, failed starts, Pause and sleep recovery, %d failures\n", failures);
    return failures != 0;
}
