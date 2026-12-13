#include "vm.h"
#include "pvg_lite.h"

#include <TargetConditionals.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <limits.h>
#include <sys/ucontext.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>

#include "usb_host.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "audio_mac.h"
#include "csr.h"
#include "dispatch.h"
#include "dt_fixup.h"
#include "exception.h"
#include "mmu.h"
#include "legacy_vmm.h"
#include "net_slirp.h"
#include "platform.h"
#include "sysreg.h"
#include "scroll_trace.h"
#include "snapshot.h"

static HvMachine m;
static HvCpu cpus[HV_MAX_CPUS]; /* the board takes them as an array */
static int ncpus = 1;
static HvVmapple board = {.ram_fd = -1};
static _Atomic int input_stopping = 1;
static _Atomic int sleeping, wake_requested; /* the guest asked to sleep (PSCI SYSTEM_SUSPEND) */
static _Atomic int host_stop, sleep_save_enabled, sleep_save_status;
static char sleep_path[PATH_MAX], sleep_ident[1024]; /* immutable after publication, until VM destruction */
static void stop_pointer(void);
/* UI display changes may arrive before or during the background machine creation. */
static os_unfair_lock display_lock = OS_UNFAIR_LOCK_INIT;
static CFTypeRef display_layer;
static int display_layer_set;
static _Atomic(HvPvgLite *) display_pvg; /* published only when the board is ready */
static HvDisk disk = {.fd = -1, .wfd = -1, .rfd = -1}, aux = {.fd = -1, .wfd = -1, .rfd = -1};
static int machine_created, signals_installed;
static uint64_t boot_args_offset;
static double boot_last_scan;
static int net_on;
static int dt_fixup_on;

/* HV_SIP (docs/sip-off.md): the kernel's live csr_config — what csr_check consults, and so what csrutil, launchd
   and everything else go by. It is enforced on every poll, so the boot-time read in csr_bootstrap, which a
   device-tree write has been seen to lose to, is not depended on.

   The variable's distance from the vectors is not the same in every kernel: using one build's distance on another
   writes 0x6f into kernel text (26B123: VBAR - 0x5CACB0 lands in __TEXT_EXEC), which stops the Mac booting. So the
   engine finds the variable where the kernel itself does: csr_check loads it, and that function's shape is the same
   from Darwin 22 through 27 (host/csr.c). It scans the kernel's text after VBAR_EL1 once, only accepts a target
   below the vectors in kernel space, and leaves SIP alone when it cannot find one. */

static int csr_want;
static uint32_t csr_value;
static uint64_t csr_va;      /* the kernel's csr_config, found by reading csr_check */
static uint64_t csr_pa;      /* where CPU 0's tables map csr_va */
static uint64_t csr_pa_vbar; /* the vectors that translation was made for */
static int csr_dbg;
/* The scan runs one 1 MB chunk per poll, starting at the vectors, so it never holds the guest for long. The five
   VMAPPLE kernels Henge runs place csr_check 4.6-5.8 MB after the vector table; 16 MB leaves room for a build that
   moves it. */
#define CSR_SCAN_SPAN (16ull << 20)
#define CSR_SCAN_CHUNK (1ull << 20)
#define CSR_SCAN_OVERLAP 64
static uint8_t csr_text[CSR_SCAN_CHUNK + CSR_SCAN_OVERLAP];
static uint64_t csr_scan_vbar, csr_scan_off;
static int csr_scan_done, csr_scan_logged;

/* Find csr_config once, from the kernel's own csr_check. Returns 1 when known, 0 while still looking. */
static int csr_locate(void) {
    if (csr_va) return 1;
    HvCpu *c0 = hv_vm_cpu(0);
    uint64_t vbar = c0 ? c0->vbar_el1 : 0;
    if (vbar >> 40 != 0xfffffe || vbar < 0x1000) return 0; /* iBoot's own low tables, not the kernel's vectors */
    if (csr_scan_vbar != vbar) { /* the vectors move once, from iBoot's to the kernel's: start over */
        csr_scan_vbar = vbar;
        csr_scan_off = 0;
        csr_scan_done = csr_scan_logged = 0;
    }
    if (csr_scan_done) return 0;
    size_t n = CSR_SCAN_CHUNK + CSR_SCAN_OVERLAP;
    if (csr_scan_off + n > CSR_SCAN_SPAN) n = (size_t)(CSR_SCAN_SPAN - csr_scan_off);
    uint64_t va = vbar + csr_scan_off;
    size_t got = 0;
    for (uint64_t p = va; p < va + n; p += 0x4000) { /* the bytes csr_check sits in, through the guest's own tables */
        HvWalk wv;
        size_t left = (size_t)(va + n - p), k = left < 0x4000 ? left : 0x4000;
        hv_mmu_walk(c0, p, HV_ACC_EXEC, 1, &wv);
        const uint8_t *src = !wv.fsc ? hv_phys_ptr(hv_vm_machine(), wv.pa, k) : NULL;
        if (src) memcpy(csr_text + got, src, k);
        else memset(csr_text + got, 0, k);
        got += k;
    }
    uint64_t found = hv_csr_config_in_text(csr_text, got, va);
    if (found) {
        /* csr_config is below the vectors, in kernel data; a stray copy of the code in iBoot's buffers decodes to
           something else, and is not accepted. */
        if (found < vbar && vbar - found < (64ull << 20)) {
            csr_va = found;
            csr_pa = 0;
            fprintf(stderr, "hengevm: SIP: csr_config at VA %#llx (csr_check found in the kernel's text)\n",
                    (unsigned long long)csr_va);
            return 1;
        }
        if (csr_dbg < 3) fprintf(stderr, "hengevm: SIP: csr_check-shaped code named %#llx, not kernel data; looking on\n",
                                 (unsigned long long)found), csr_dbg++;
    }
    csr_scan_off += CSR_SCAN_CHUNK;
    if (csr_scan_off >= CSR_SCAN_SPAN) {
        csr_scan_done = 1;
        if (!csr_scan_logged++)
            fprintf(stderr, "hengevm: SIP: no csr_check in the kernel text; leaving SIP as it is\n");
    }
    return 0;
}

static void csr_poll(void) {
    if (!csr_want) return;
    if (!csr_locate()) return;
    HvCpu *c0 = hv_vm_cpu(0);
    uint64_t vbar = c0->vbar_el1;
    if (csr_pa_vbar != vbar || !csr_pa) { /* translate for the vectors the guest has now */
        HvWalk wv;
        hv_mmu_walk(c0, csr_va, HV_ACC_READ, 1, &wv);
        if (wv.fsc) {
            if (csr_dbg < 3) fprintf(stderr, "hengevm: SIP: csr_config walk fsc %u (VA %#llx, VBAR %#llx)\n",
                                     (unsigned)wv.fsc, (unsigned long long)csr_va, (unsigned long long)vbar), csr_dbg++;
            return;
        }
        csr_pa = wv.pa;
        csr_pa_vbar = vbar;
    }
    uint32_t *p = hv_phys_ptr(hv_vm_machine(), csr_pa, 4);
    if (!p || *p == csr_value) return;
    uint32_t was = *p;
    *p = csr_value;
    fprintf(stderr, "hengevm: SIP: the kernel's csr_config %#x -> %#x (VA %#llx, PA %#llx)\n", was, csr_value,
            (unsigned long long)csr_va, (unsigned long long)csr_pa);
}

/* The lab's "setcsr 0xNN": write the kernel's live value by hand, through the same locator. */
int hv_vm_sip_poke(uint32_t value, uint32_t *was, uint64_t *va_out) {
    if (!csr_va)
        for (int i = 0; i <= (int)(CSR_SCAN_SPAN / CSR_SCAN_CHUNK) && !csr_va && !csr_scan_done; i++) csr_locate();
    if (!csr_va) return -1;
    HvCpu *c0 = hv_vm_cpu(0);
    HvWalk wv;
    hv_mmu_walk(c0, csr_va, HV_ACC_READ, 1, &wv);
    uint32_t *p = !wv.fsc ? hv_phys_ptr(hv_vm_machine(), wv.pa, 4) : NULL;
    if (!p) return -1;
    if (was) *was = *p;
    if (va_out) *va_out = csr_va;
    *p = value;
    csr_pa = wv.pa, csr_pa_vbar = c0->vbar_el1;
    return 0;
}
static void (*extra_poll)(void);
static void (*exit_cb)(int);
static pthread_t secondary_threads[HV_MAX_CPUS], kicker;
static int secondary_started[HV_MAX_CPUS], kicker_started;
static _Atomic int kicker_stopped, kicker_waiting;
static pthread_mutex_t kicker_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t kicker_cv = PTHREAD_COND_INITIALIZER;
static pthread_t primary_thread;
static int primary_started, cpu0_ours, sound_on;
/* Instant resume: a pause stops the CPUs and quiets the devices without taking the machine apart. */
static pthread_mutex_t pause_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cv = PTHREAD_COND_INITIALIZER;
static int pause_state; /* 0 running, 1 pausing, 2 paused, 3 it stopped instead */
static int pause_clean; /* paused with nothing in flight: it can be saved */
static uint64_t paused_counter; /* the guest's virtual counter when its CPUs stopped */
static int64_t paused_wall_ns;  /* and the wall clock then */
static _Atomic int nudge_after_start; /* resumed: tell the guest someone is here as soon as it runs */
static int wake_display_on_start; /* set while all CPUs and the previous kicker are stopped */

HvMachine *hv_vm_machine(void) { return &m; }
HvVmapple *hv_vm_board(void) { return &board; }
HvCpu *hv_vm_cpu(int index) { return index >= 0 && index < ncpus ? &cpus[index] : NULL; }
int hv_vm_ncpus(void) { return ncpus; }

/* arm64 boot_args: {u16 Revision, u16 Version, u64 virtBase, physBase, memSize,
   topOfKernelData, Video {baseAddr, display, rowBytes, width, height, depth}, ...}.
   Found by scanning page starts for one whose physBase is the RAM base. */
int hv_vm_boot_display(HvBootDisplay *d) {
    /* What the guest's GPU has drawn, once it has drawn anything. */
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (!pvg) return -1;
    const uint8_t *frame;
    uint32_t fw, fh;
    if (hv_pvg_lite_frame(pvg, &frame, &fw, &fh) == 0) {
        d->pixels = (uint8_t *)frame;
        d->width = fw, d->height = fh, d->stride = fw * 4;
        return 0;
    }
    uint8_t *ram = board.ram;
    uint64_t size = board.ram_size;
    if (!ram) return -1;
    for (int pass = 0; pass < 2; pass++) {
        if (!boot_args_offset || pass) {
            /* A full scan at most every 2 s; boot_args sits low in RAM
               (iBoot puts it near 0x78ed0000), so the first GB is enough. */
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            double now = ts.tv_sec + ts.tv_nsec * 1e-9;
            if (now - boot_last_scan < 2) return -1;
            boot_last_scan = now;
            if (pass && boot_args_offset) boot_args_offset = 0;
            uint64_t limit = size < (1ull << 30) ? size : 1ull << 30;
            for (uint64_t off = 0; off + 0x1000 <= limit && !boot_args_offset; off += 0x4000) {
                const uint64_t *q = (const uint64_t *)(ram + off);
                const uint16_t *h = (const uint16_t *)(ram + off);
                if (h[0] < 2 || h[0] > 3 || h[1] < 1 || h[1] > 3) continue; /* boot_args: revision, version */
                if (q[1] >> 40 != 0xfffffe || q[2] < VMAPPLE_MEM || q[2] >= VMAPPLE_MEM + size || q[3] == 0 || q[3] > size) continue;
                uint64_t base = q[5], row = q[7], w = q[8], hh = q[9], depth = q[10];
                if (w < 320 || w > 8192 || hh < 200 || hh > 8192 || row < w * 4 || (depth & 0xff) != 32) continue;
                if (base < VMAPPLE_MEM || base - VMAPPLE_MEM + row * hh > size) continue;
                boot_args_offset = off;
            }
        }
        if (!boot_args_offset) return -1;
        const uint64_t *q = (const uint64_t *)(ram + boot_args_offset);
        uint64_t base = q[5], row = q[7], w = q[8], hh = q[9];
        if (q[1] >> 40 == 0xfffffe && w >= 320 && w <= 8192 && hh >= 200 && hh <= 8192 && base >= VMAPPLE_MEM &&
            base - VMAPPLE_MEM + row * hh <= size) {
            d->pixels = ram + (base - VMAPPLE_MEM);
            d->width = (uint32_t)w, d->height = (uint32_t)hh, d->stride = (uint32_t)row;
            return 0;
        }
    }
    return -1;
}
void hv_vm_set_poll(void (*poll)(void)) { extra_poll = poll; }

const char *hv_vm_reason_name(int r) {
    switch (r) {
    case HV_EXIT_HALT: return "halt";
    case HV_EXIT_WFI: return "wfi with nothing to wake it";
    case HV_EXIT_UNSUPPORTED: return "unsupported";
    case HV_EXIT_FAULT_LOOP: return "fault on the exception vector";
    default: return "other";
    }
}

/* Host-side device work on CPU 0's thread each tick. */
static int kernel_vectors_seen;
static void board_poll(void) {
    if (extra_poll) extra_poll();
    csr_poll();
    if (dt_fixup_on) {
        /* The identity scan runs on its own thread (dt_fixup.c). Once the guest's
           GPU has drawn, the kernel has the tree in its registry: stop. */
        if (hv_vm_gpu_frames() > 0) {
            hv_dt_fixup_stop();
            dt_fixup_on = 0;
        }
        /* iBoot's vectors are low; the kernel's are in kernel space. From the handoff on, boot_args exists and XNU's
           arm_init is about to copy it, so the boot-args search may look every millisecond (dt_fixup.c). */
        if (!kernel_vectors_seen) {
            HvCpu *c0 = hv_vm_cpu(0);
            if (c0 && c0->vbar_el1 >> 40 == 0xfffffe) {
                kernel_vectors_seen = 1;
                hv_dt_fixup_kernel_up();
                hv_dt_fixup_handoff();
            }
        }
    }
    if (net_on) hv_net_poll();
}

static int fail(char *err, size_t n, const char *msg) {
    if (err && n) snprintf(err, n, "%s", msg);
    return -1;
}

/* A branch landing where no translation is (an illegal instruction, or a fault
   fetching one): say where, and which direct branches in translated code lead
   there, for a crash report cannot. */
static struct sigaction prior_ill, prior_bus, prior_segv;
static void on_ill(int sig, siginfo_t *info, void *ctx) {
    ucontext_t *uc = ctx;
    uint64_t pc = uc->uc_mcontext->__ss.__pc, rx = (uint64_t)(uintptr_t)m.jit.base, size = (uint64_t)m.jit.capacity * 4;
    uint64_t used = (uint64_t)hv_jit_extent(&m.jit) * 4;
    int in_rx = pc >= rx && pc < rx + size;
    int fetch = (uint64_t)(uintptr_t)info->si_addr == pc;
    if (sig == SIGILL || in_rx || fetch) {
        fprintf(stderr, "hengevm: signal %d in translated code: pc %llx (rx %llx size %llx used %llx, pc is rx%+lld), full flushes %llu, evictions %llu, lr %llx, addr %p\n",
                sig, (unsigned long long)pc, (unsigned long long)rx, (unsigned long long)size, (unsigned long long)used, (long long)(pc - rx),
                (unsigned long long)m.stats.block_flushes, (unsigned long long)m.stats.evictions, (unsigned long long)uc->uc_mcontext->__ss.__lr, info->si_addr);
        for (int i = 0; i < 29; i++) fprintf(stderr, "x%d=%llx%c", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i], i % 6 == 5 ? '\n' : ' ');
        fprintf(stderr, "\n");
        fprintf(stderr, "sp=%llx ram %llx size %llx\n", (unsigned long long)uc->uc_mcontext->__ss.__sp, (unsigned long long)(uintptr_t)board.ram, (unsigned long long)board.ram_size);
        {
            uint64_t x7 = uc->uc_mcontext->__ss.__x[7], x28 = uc->uc_mcontext->__ss.__x[28];
            if (x7 >= x28 && x7 < x28 + sizeof(HvCpu)) {
                const uint64_t *ent = (const uint64_t *)(uintptr_t)(x7 + 0x500);
                fprintf(stderr, "tlb entry at +%llx:", (unsigned long long)(x7 - x28));
                for (int i = 0; i < 16; i++) fprintf(stderr, " %llx", (unsigned long long)ent[i]);
                fprintf(stderr, "\n");
            }
        }
        for (int i = 0; i < ncpus; i++)
            fprintf(stderr, "  cpu %d: guest pc %llx el%u miss site %llx\n", i, (unsigned long long)cpus[i].pc, cpus[i].el, (unsigned long long)cpus[i].miss_site);
        if (in_rx) { /* the code it ran up to here, as it stands */
            uint64_t from = pc - 0x300 < rx ? rx : pc - 0x300;
            fprintf(stderr, "  words from rx+%llx:", (unsigned long long)(from - rx));
            for (uint64_t at = from; at < pc + 0x600 && at < rx + size; at += 4) {
                if (((at - from) & 0x1f) == 0) fprintf(stderr, "\n   ");
                fprintf(stderr, " %08x", *(const uint32_t *)(uintptr_t)at);
            }
            fprintf(stderr, "\n");
        }
        { /* x15 after a chained exit's check: the literal it loaded. Which exits, and where do they go now? */
            uint64_t x15 = uc->uc_mcontext->__ss.__x[15];
            const uint32_t *w15 = (const uint32_t *)(uintptr_t)rx;
            uint64_t n15 = used / 4 < m.jit.capacity ? used / 4 : m.jit.capacity;
            int shown = 0;
            for (uint64_t k = 0; k + 8 < n15 && shown < 12; k++) {
                if ((w15[k] & 0xff00001fu) != 0x5800000fu) continue; /* ldr x15, literal */
                int64_t lo = (int64_t)(int32_t)(w15[k] << 8) >> 13;
                uint64_t at = k + (uint64_t)lo;
                if (at + 1 >= n15) continue;
                uint64_t lit = w15[at] | (uint64_t)w15[at + 1] << 32;
                if (lit != x15) continue;
                /* eor x6; orr; cbnz; B */
                uint32_t b = w15[k + 4];
                if ((b & 0xfc000000u) != 0x14000000u) continue;
                int64_t off = (int64_t)(b << 6) >> 6;
                fprintf(stderr, "  exit at rx+%llx: B word %08x to rx+%llx\n", (unsigned long long)(k + 4) * 4, b, (unsigned long long)((int64_t)(k + 4) + off) * 4);
                shown++;
            }
        }
        if (!in_rx || pc >= rx + used) {
            /* Who branches there? */
            const uint32_t *w = (const uint32_t *)(uintptr_t)rx;
            int found = 0;
            uint64_t words = used / 4 < m.jit.capacity ? used / 4 : m.jit.capacity;
            for (uint64_t k = 0; k < words && found < 8; k++) {
                uint32_t i = w[k];
                int64_t off;
                if ((i & 0x7c000000u) == 0x14000000u) off = (int64_t)(i << 6) >> 6;
                else if ((i & 0xff000010u) == 0x54000000u || (i & 0x7e000000u) == 0x34000000u) off = (int64_t)(int32_t)(i << 8) >> 13;
                else if ((i & 0x7e000000u) == 0x36000000u) off = (int64_t)(int32_t)(i << 13) >> 18;
                else continue;
                if (rx + k * 4 + (uint64_t)(off * 4) != pc && rx + k * 4 + (uint64_t)(off * 4) != pc - 4) continue;
                found++;
                fprintf(stderr, "  branch at rx+%llx (word %08x) leads there; around it:", (unsigned long long)k * 4, i);
                for (int64_t d = -6; d <= 3; d++)
                    if ((int64_t)k + d >= 0 && (uint64_t)((int64_t)k + d) < words) fprintf(stderr, " %08x", w[k + d]);
                fprintf(stderr, "\n");
            }
            if (!found) fprintf(stderr, "  no direct branch in %llu MB of code leads there\n", (unsigned long long)(used >> 20));
            /* Which slot or cache entry holds it? */
            for (uint32_t k = 0; k < m.max_slots; k++)
                if (m.slots && m.slots[k] == pc) fprintf(stderr, "  chain slot %u holds it\n", k);
        }
        fflush(stderr);
    }
    struct sigaction *prior = sig == SIGILL ? &prior_ill : sig == SIGBUS ? &prior_bus : &prior_segv;
    sigaction(sig, prior, NULL);
}

void (*hv_prof_register)(void);

void hv_vm_set_display_layer(void *layer) {
    CFTypeRef retained = layer ? CFRetain(layer) : NULL;
    os_unfair_lock_lock(&display_lock);
    CFTypeRef previous = display_layer;
    display_layer = retained;
    display_layer_set = 1;
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (pvg) hv_pvg_lite_set_layer(pvg, layer);
    os_unfair_lock_unlock(&display_lock);
    if (previous) CFRelease(previous);
}

uint64_t hv_vm_gpu_frames(void) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    return pvg ? hv_pvg_lite_gpu_frames(pvg) : 0;
}

int hv_vm_display_off(void) {
    return hv_pvg_lite_display_off(atomic_load_explicit(&display_pvg, memory_order_acquire));
}

int hv_vm_create(const HvVmConfig *c, char *err, size_t errlen) {
    if (machine_created) return fail(err, errlen, "The previous machine has not been released.");
    if (primary_started) {
        pthread_join(primary_thread, NULL);
        primary_started = 0;
    }
    if (!c->rom || !c->disk || !c->aux) return fail(err, errlen, "The ROM, disk and auxiliary storage are all needed.");
    atomic_store(&host_stop, 0);
    atomic_store(&sleep_save_enabled, 0);
    atomic_store(&sleep_save_status, 0);
    atomic_store(&sleeping, 0);
    atomic_store(&wake_requested, 0);
    atomic_store(&nudge_after_start, 0);
    wake_display_on_start = 0;
    hv_psci_take_held_jump(); /* no pending clock adjustment can cross machines */
    machine_created = 1;
    struct sigaction ill = {.sa_flags = SA_SIGINFO | SA_ONSTACK};
    ill.sa_sigaction = on_ill;
    if (!signals_installed) {
        sigaction(SIGILL, &ill, &prior_ill);
        sigaction(SIGBUS, &ill, &prior_bus);
        sigaction(SIGSEGV, &ill, &prior_segv);
        signals_installed = 1;
    }
    signal(SIGPIPE, SIG_IGN); /* a guest connection closing at the far end must not end the machine */
    if (hv_disk_open(&disk, c->disk, 0, 0) != 0) return fail(err, errlen, "Cannot open the disk image.");
    if (hv_disk_open(&aux, c->aux, c->aux_offset ? c->aux_offset : 16384, 0) != 0)
        return fail(err, errlen, "Cannot open the auxiliary storage.");
    size_t jit = c->jit_bytes ? c->jit_bytes : (size_t)768 << 20;
    int r = c->jit_rx ? hv_machine_init_jit(&m, c->jit_rx, c->jit_rw, jit) : hv_machine_init(&m, jit);
    if (r != 0) return fail(err, errlen, "Cannot set up the JIT region.");
    m.log = c->log;
    hv_scroll_trace_setup(&m);
    m.gen_checks = getenv("HV_JIT_POISON") != NULL;
    if (getenv("HV_SLOW_MEM")) m.slow_mem = 1; /* debugging: every load and store through the helper */
    ncpus = c->ncpus < 1 ? 1 : c->ncpus > HV_MAX_CPUS ? HV_MAX_CPUS : c->ncpus;
    const char *hz = getenv("HV_HZ");
    hv_qos_frames_init(&m.qos, ncpus, getenv("HV_EFFICIENCY_FRAME_BOOST"), hz ? atoi(hz) : 60);
    m.big_lock_on = ncpus > 1 && getenv("HV_BIG_LOCK"); /* debugging: one CPU in guest code at a time */
    /* Every Mac reports a real Mac's identity (devices/platform.c, upstream's iDream port): a serial, board serial,
       model number and en0 address derived from the ECID (or chosen in the app), and one of Apple's models. */
    uint8_t mac[6];
    if (c->has_mac_en0) memcpy(mac, c->mac_en0, 6);
    else hv_platform_mac_from_ecid(c->ecid, mac);
    HvPlatformId id;
    hv_platform_from_ecid(&id, c->ecid, mac, c->serial);
    if (c->model && *c->model) hv_platform_model(&id, c->model);
    if (c->model_id && *c->model_id) hv_platform_model(&id, c->model_id); /* the picker's model: the profile follows it */
    if (c->product_name && *c->product_name) snprintf(id.product_name, sizeof id.product_name, "%s", c->product_name);
    if (c->soc_name && *c->soc_name) snprintf(id.soc_name, sizeof id.soc_name, "%s", c->soc_name);
    if (c->mlb && hv_platform_mlb_valid(c->mlb) && strncmp(c->mlb, id.serial, 5) == 0)
        snprintf(id.mlb, sizeof id.mlb, "%s", c->mlb);
    HvCfgParams cfg = {.nr_cpus = (uint32_t)ncpus, .ecid = c->ecid, .seed = c->seed, .omit_sound_device = c->omit_sound_device,
                       .serial = id.serial, .model = id.model, .mlb = id.mlb, .soc_name = id.soc_name};
    memcpy(cfg.mac_en0, mac, 6);
    if (c->has_mac_en0) {
        memcpy(cfg.mac_en1, mac, 6);
        cfg.mac_en1[5] = (uint8_t)(mac[5] + 1);
        memcpy(cfg.mac_wifi0, mac, 6);
        cfg.mac_wifi0[5] = (uint8_t)(mac[5] + 2);
        memcpy(cfg.mac_bt0, mac, 6);
        cfg.mac_bt0[5] = (uint8_t)(mac[5] + 3);
    }
    if (!c->installer) fprintf(stderr, "hengevm: Mac identity: %s (%s), serial %s\n", id.product_name, id.model, id.serial);
    if (c->installer) cfg.run_installer1 = cfg.run_installer2 = 1;
    if (getenv("HV_RUN_INSTALLER")) { /* experiment: "a,b" for the two installer words */
        unsigned a = 0, b2 = 0;
        sscanf(getenv("HV_RUN_INSTALLER"), "%u,%u", &a, &b2);
        cfg.run_installer1 = a, cfg.run_installer2 = b2;
    }
    if (hv_vmapple_create(&board, &m, cpus, (c->ram_mb ? c->ram_mb : 2048) << 20, &disk, &aux, &cfg, mac) != 0)
        return fail(err, errlen, "Cannot build the machine (not enough memory for the guest's RAM?).");
    if (hv_vmapple_load_rom(&board, c->rom) != 0) return fail(err, errlen, "Cannot read the ROM (AVPBooter.vmapple2.bin).");
    hv_vmapple_reset_cpu(&board);
    int account_compat = c->account_compat && !c->installer;
    if (getenv("HV_ACCOUNT_COMPAT")) account_compat = !c->installer; /* bring-up and tests */
    if (account_compat) hv_legacy_vmm_configure(&m);
    hv_dt_fixup_set_identity(c->installer ? NULL : &id);
    hv_dt_fixup_untouched_zero(board.ram_fd < 0);
    kernel_vectors_seen = 0;
    dt_fixup_on = !c->installer && hv_dt_fixup_start(board.ram, board.ram_size, VMAPPLE_MEM,
                                                     c->product_name && *c->product_name ? c->product_name : id.product_name,
                                                     c->model_id && *c->model_id ? c->model_id : id.model);
    if (dt_fixup_on) hv_dt_fixup_run();
    const char *sv = getenv("HV_SIP");
    /* HV_SIP_NO_LIVE (lab): set the value in the boot tree only (with HV_SIP_DT=1), leaving the kernel's live
       csr_config alone, so a boot shows which value the boot path delivered. See docs/sip-off.md. */
    csr_want = sv && *sv && !getenv("HV_SIP_NO_LIVE");
    csr_value = csr_want ? ((uint32_t)strtoull(sv, NULL, 0) & ~0x10u) : 0; /* the kernel strips AppleInternal */
    csr_va = csr_pa = csr_pa_vbar = 0;
    csr_scan_vbar = csr_scan_off = 0;
    csr_scan_done = csr_scan_logged = csr_dbg = 0;
    if (board.net && !c->no_net) {
        if (hv_net_attach(&m, board.net) != 0) fprintf(stderr, "hengevm: user-mode network unavailable\n");
        else net_on = 1;
    }
    sound_on = board.snd && !c->no_sound;
    if (sound_on) hv_audio_attach(board.snd);
    pause_state = 0;
    board.poll = board_poll;
    if (board.vusb && getenv("HV_VUSB_PROBE")) hv_usb_probe_start(board.vusb);
    // The setter and publication share this lock: an older preboot target can
    // never overwrite a monitor change made while the board was being built.
    os_unfair_lock_lock(&display_lock);
    if (display_layer_set && board.pvg) hv_pvg_lite_set_layer(board.pvg, (void *)display_layer);
    atomic_store_explicit(&display_pvg, board.pvg, memory_order_release);
    os_unfair_lock_unlock(&display_lock);
    atomic_store(&input_stopping, 0);
    return 0;
}

void hv_vm_destroy(void) {
    if (primary_started && !pthread_equal(primary_thread, pthread_self())) {
        pthread_join(primary_thread, NULL);
        primary_started = 0;
    }
    if (!machine_created) return;
    /* The bridge excludes readers. Unpublish the display before draining
       queued GPU work; completion callbacks still need the GIC and RAM. */
    os_unfair_lock_lock(&display_lock);
    atomic_store_explicit(&display_pvg, NULL, memory_order_release);
    os_unfair_lock_unlock(&display_lock);
    stop_pointer();
    hv_net_detach();
    net_on = 0;
    hv_audio_detach();
    /* The identity scan reads and writes guest RAM on its own thread until the GPU draws and vmm-present is cleared
       (about a minute): a Mac stopped before then still has it running. It must be gone before the RAM is. */
    hv_dt_fixup_join();
    dt_fixup_on = 0;
    hv_vmapple_destroy(&board);
    hv_disk_close(&disk);
    hv_disk_close(&aux);
    hv_machine_free(&m);
    memset(cpus, 0, sizeof cpus);
    ncpus = 0;
    boot_args_offset = 0;
    boot_last_scan = 0;
    extra_poll = NULL;
    machine_created = 0;
}

static int any_cpu_active(void) {
    for (int i = 0; i < ncpus; i++)
        if (__atomic_load_n(&m.percpu[i].active, __ATOMIC_SEQ_CST)) return 1;
    return 0;
}

static void wake_kicker(void) {
    if (!atomic_load(&kicker_waiting)) return;
    pthread_mutex_lock(&kicker_mu);
    pthread_cond_signal(&kicker_cv);
    pthread_mutex_unlock(&kicker_mu);
}

static void stop_kicker(void) {
    atomic_store(&kicker_stopped, 1);
    wake_kicker();
}

#define HID_F20 0x6f /* the wake key: nothing in macOS uses F20 */
static void wake_display(void);

/* hv_vm_start holds pause_mu until it has all the join handles and has retired the
   single-use snapshot. Even a secondary must not change the guest disk before then. */
static int start_ok;
static int worker_ready(void) {
    pthread_mutex_lock(&pause_mu);
    int ok = start_ok;
    pthread_mutex_unlock(&pause_mu);
    return ok;
}

static void *kicker_thread(void *unused) {
    (void)unused;
    if (!worker_ready()) return NULL;
    /* A user wake from guest sleep comes back as a dark wake: this platform gives macOS no wake reason ("DarkWake
       from Invalid"), and the Mac sleeps again about 20 s later unless HID activity promotes it to a full wake.
       The user's own key or click is not enough (issue #47 lab, 24G90): reports that reach macOS in one burst while
       it is still waking can go unnoticed, and a `pmset sleepnow` with the display on never sets the display-off
       flag (pvg op 9) that wake_display() waits for. So tap F20 once a second, whatever that flag says, until 5 s
       after the Mac first takes a key report, for at most 15 s; never the user's key or click. In the lab the wake
       turned full within a second of the reports that kept coming. An RTC wake stays dark. */
    uint64_t start = wake_display_on_start ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    wake_display_on_start = 0;
    uint64_t next = NSEC_PER_SEC, keys_at_start = start ? hv_xhci_keys_delivered(board.usb) : 0, first_taken = 0;
    uint64_t nudge = atomic_exchange(&nudge_after_start, 0) ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 200 * NSEC_PER_MSEC : 0;
    int taps = 0;
    while (!atomic_load(&kicker_stopped)) {
        if (!nudge && !any_cpu_active()) {
            pthread_mutex_lock(&kicker_mu);
            /* Publish before checking again so a CPU leaving WFI cannot miss this waiter. */
            atomic_store(&kicker_waiting, 1);
            while (!any_cpu_active() && !atomic_load(&kicker_stopped))
                pthread_cond_wait(&kicker_cv, &kicker_mu);
            atomic_store(&kicker_waiting, 0);
            pthread_mutex_unlock(&kicker_mu);
            if (atomic_load(&kicker_stopped)) break;
        }
        usleep(1000);
        /* Keep the display nudge with this run. A delayed block could wake a later sleeping Mac. */
        if (nudge && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= nudge) {
            nudge = 0;
            hv_vm_mouse_move(1, 0);
            hv_vm_mouse_move(-1, 0);
        }
        if (start) {
            uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start, keys = hv_xhci_keys_delivered(board.usb);
            if (!first_taken && keys > keys_at_start) first_taken = elapsed;
            if ((first_taken && elapsed > first_taken + 5 * NSEC_PER_SEC) || elapsed > 15 * NSEC_PER_SEC) {
                if (first_taken)
                    fprintf(stderr, "hengevm: wake: %d wake keys; the Mac took key reports from %.1f s (%llu in all)\n", taps,
                            first_taken / 1e9, (unsigned long long)(keys - keys_at_start));
                else fprintf(stderr, "hengevm: wake: the Mac took none of %d wake keys in 15 s\n", taps);
                start = 0;
            } else if (elapsed >= next) {
                taps++;
                hv_xhci_key(board.usb, HID_F20, 1); /* two reports, read in turn */
                hv_xhci_key(board.usb, HID_F20, 0);
                next = elapsed + NSEC_PER_SEC;
            }
        }
        if (any_cpu_active()) {
            hv_machine_kick_all(&m);
            static unsigned kicks;
            /* Which guest processes and QoS the CPUs run: --stats, and the efficiency cores' load (HvQos). */
            if ((m.stats_interval || m.qos.on) && !(++kicks & 3)) hv_proc_sample_all(&m);
        }
    }
    return NULL;
}

/* A thread that runs guest code. While a block runs its SP register holds the
   guest's SP, a guest address, so the kernel must never push a signal frame
   there: other threads take the asynchronous signals, and a handler that does
   run here (a fault) gets a stack of its own. */
static pthread_key_t stack_key;
static pthread_once_t stack_key_once = PTHREAD_ONCE_INIT;
static void free_cpu_stack(void *memory) {
    stack_t disabled = {.ss_flags = SS_DISABLE};
    sigaltstack(&disabled, NULL);
    free(memory);
}
static void make_stack_key(void) { pthread_key_create(&stack_key, free_cpu_stack); }

void hv_vm_prepare_cpu_thread(void) {
    static __thread int done;
    if (done) return;
    done = 1;
    if (hv_prof_register) hv_prof_register();
    stack_t ss = {.ss_sp = malloc(1u << 16), .ss_size = 1u << 16, .ss_flags = 0};
    if (ss.ss_sp) {
        sigaltstack(&ss, NULL);
        pthread_once(&stack_key_once, make_stack_key);
        pthread_setspecific(stack_key, ss.ss_sp);
    }
    sigset_t set;
    sigfillset(&set);
    sigdelset(&set, SIGSEGV), sigdelset(&set, SIGBUS), sigdelset(&set, SIGILL), sigdelset(&set, SIGTRAP), sigdelset(&set, SIGFPE);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
}

/* iOS parks default-QoS threads on efficiency cores readily; the guest's CPUs are what the user waits on. */
void hv_vm_cpu_qos(void) {
    hv_vm_prepare_cpu_thread();
    /* HV_QOS=ui|init|default (testing): the class the guest's CPUs run at. */
    const char *q = getenv("HV_QOS");
#if TARGET_OS_IPHONE
    qos_class_t c = QOS_CLASS_USER_INITIATED;
#else
    qos_class_t c = QOS_CLASS_DEFAULT;
#endif
    if (q && !strcmp(q, "ui")) c = QOS_CLASS_USER_INTERACTIVE;
    else if (q && !strcmp(q, "init")) c = QOS_CLASS_USER_INITIATED;
    else if (q && !strcmp(q, "default")) c = QOS_CLASS_DEFAULT;
    if (c != QOS_CLASS_DEFAULT) pthread_set_qos_class_self_np(c, 0);
    hv_qos_base = c; /* what the CPUs go back to from the efficiency cores (HvQos) */
}

/* CPUs 1 and up: run whenever PSCI CPU_ON starts them; the machine stops with CPU 0. */
static void *secondary_thread(void *arg) {
    if (!worker_ready()) return NULL;
    HvCpu *c = arg;
    hv_vm_cpu_qos();
    int r = hv_run(c);
    if (!c->halted)
        fprintf(stderr, "hengevm: cpu %u stopped (%s) at pc %llx el%u\n", c->index, hv_vm_reason_name(r),
                (unsigned long long)c->pc, c->el);
    return NULL;
}

/* The network cable out for a moment and back in, as a Mac waking from sleep sees its network come back: macOS
   renews its address and lets connections that died while it was saved go at once. */
void hv_vm_link_flap(void) {
    if (!machine_created || !board.net) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        if (!machine_created || !board.net || hv_vm_paused()) return;
        hv_dev_lock(&m);
        hv_virtio_net_set_link(board.net, 0);
        hv_dev_unlock(&m);
        fprintf(stderr, "hengevm: network link down (after a resume)\n");
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            if (!machine_created || !board.net) return;
            hv_dev_lock(&m);
            hv_virtio_net_set_link(board.net, 1);
            hv_dev_unlock(&m);
            fprintf(stderr, "hengevm: network link up\n");
        });
    });
}

int hv_vm_disk_identity(char *out, size_t n) {
    struct stat a, b;
    if (disk.fd < 0 || aux.fd < 0 || fstat(disk.fd, &a) != 0 || fstat(aux.fd, &b) != 0) return -1;
    snprintf(out, n, "disk %llu %lld %ld.%09ld aux %llu %lld %ld.%09ld", (unsigned long long)a.st_ino, (long long)a.st_size,
             (long)a.st_mtimespec.tv_sec, (long)a.st_mtimespec.tv_nsec, (unsigned long long)b.st_ino, (long long)b.st_size,
             (long)b.st_mtimespec.tv_sec, (long)b.st_mtimespec.tv_nsec);
    return 0;
}

void hv_vm_flush_disks(void) {
    hv_disk_flush(&disk);
    hv_disk_flush(&aux);
}

int hv_vm_run_cpu0(void) {
    return hv_run(&cpus[0]);
}

int hv_vm_paused(void);
static void set_pause_state(int v) {
    pthread_mutex_lock(&pause_mu);
    pause_state = v;
    pthread_cond_broadcast(&pause_cv);
    pthread_mutex_unlock(&pause_mu);
}

/* Every CPU halted to be saved (a CPU stopping the machine itself at the same moment keeps its own reason). */
static int all_saving(void) {
    for (int i = 0; i < ncpus; i++) {
        int h = atomic_load(&cpus[i].halted);
        if (h != HV_HALT_SAVE && h != HV_HALT_SLEEP) return 0;
    }
    return 1;
}

/* A sleeping Mac holds no CPU: this thread polls the wake sources (input, the RTC alarm) every 100 ms, or a safety
   timeout when HV_SLEEP_TIMEOUT is set, and runs the Mac on with hv_vm_continue. */
static double mono_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void start_sleep_monitor(void);
static void sleep_finish(int result);

void hv_vm_set_sleep_save(const char *path, const char *ident) {
    if (atomic_load(&sleep_save_enabled)) return;
    if (strlcpy(sleep_path, path, sizeof sleep_path) >= sizeof sleep_path ||
        strlcpy(sleep_ident, ident, sizeof sleep_ident) >= sizeof sleep_ident) {
        atomic_store(&sleep_save_enabled, -1);
        return;
    }
    atomic_store(&sleep_save_enabled, 1);
}

int hv_vm_sleep_save_status(void) {
    if (!atomic_load(&sleeping)) return 0;
    int enabled = atomic_load(&sleep_save_enabled);
    return enabled > 0 ? atomic_load(&sleep_save_status) : enabled;
}

int hv_vm_sleep_save_cancelled(void) {
    return atomic_load(&sleeping) &&
           (atomic_load(&wake_requested) || atomic_load(&host_stop) || hv_pl031_alarm_pending(board.rtc));
}

/* Normal CPU exit goes through cpu0_thread. Here CPU 0 has already exited, so the monitor
   must release the bridge too. Never run on after a failed attempt to retire a save. */
static void sleep_stopped(int requested) {
    if (requested) atomic_store(&cpus[0].halted, HV_HALT_HOST);
    set_pause_state(3); /* no CPU remains to service a racing background Pause */
    atomic_store(&sleeping, 0);
    sleep_finish(-1);
    if (exit_cb) exit_cb(HV_EXIT_HALT);
}

static void *sleep_monitor(void *unused) {
    (void)unused;
    double t0 = mono_s();
    const char *st = getenv("HV_SLEEP_TIMEOUT");
    double timeout = st ? atof(st) : 0;
    for (;;) {
        pthread_mutex_lock(&pause_mu);
        int paused = pause_state == 2;
        pthread_mutex_unlock(&pause_mu);
        if (!paused) return NULL;
        if (atomic_load(&host_stop)) {
            sleep_stopped(1);
            return NULL;
        }
        if (atomic_load(&wake_requested)) {
            fprintf(stderr, "hengevm: wake: input after %.1f s asleep\n", mono_s() - t0);
            break;
        }
        if (hv_pl031_alarm_pending(board.rtc)) {
            fprintf(stderr, "hengevm: wake: RTC alarm after %.1f s asleep\n", mono_s() - t0);
            break;
        }
        if (timeout > 0 && mono_s() - t0 >= timeout) {
            fprintf(stderr, "hengevm: wake: HV_SLEEP_TIMEOUT after %.1f s asleep\n", mono_s() - t0);
            break;
        }
        if (hv_vm_sleep_save_status() == 1) {
            /* Saving here, with every CPU and the GPU already stopped, serializes publication
               with all wake sources. Input can still interrupt the write between batches. */
            char error[256];
            int rc = hv_snapshot_save(sleep_path, sleep_ident, error, sizeof error);
            atomic_store(&sleep_save_status, rc ? -1 : 2);
            fprintf(stderr, "hengevm: sleep: %s\n", rc ? error : "saved for recovery");
            continue;
        }
        usleep(100000);
    }
    if (hv_vm_continue(hv_vm_sleep_save_status() == 2 ? sleep_path : NULL) != 0)
        sleep_stopped(atomic_load(&host_stop));
    return NULL;
}

/* The CLI's CPU 0 runner waits here while the wake monitor holds the machine (the app's cpu0_thread just returns). */
static pthread_mutex_t sleep_done_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sleep_done_cv = PTHREAD_COND_INITIALIZER;
static int sleep_done; /* 0 waiting, 1 run on, -1 could not start or stopped by the host */

static void sleep_finish(int result) {
    pthread_mutex_lock(&sleep_done_mu);
    sleep_done = result;
    pthread_cond_broadcast(&sleep_done_cv);
    pthread_mutex_unlock(&sleep_done_mu);
}

int hv_vm_sleep_wait(void) {
    if (hv_vm_finish_pause() != 0) return -1;
    pthread_mutex_lock(&sleep_done_mu);
    sleep_done = 0;
    pthread_mutex_unlock(&sleep_done_mu);
    start_sleep_monitor();
    pthread_mutex_lock(&sleep_done_mu);
    while (!sleep_done) pthread_cond_wait(&sleep_done_cv, &sleep_done_mu);
    int result = sleep_done;
    sleep_done = 0;
    pthread_mutex_unlock(&sleep_done_mu);
    return result == 1 ? 0 : -1;
}

void hv_vm_end_boot_watch(void) {
    /* The tree watcher re-patches every millisecond until the first frame shown on a display layer, or for 120 s. A
       Mac asleep took its tree long ago; without this, a sleep within two minutes of a boot with no layer (the lab's
       CLI, issue #47) cost about 2 % of a core until the watcher gave up. */
    if (dt_fixup_on) {
        hv_dt_fixup_stop_asleep();
        dt_fixup_on = 0;
    }
    hv_dt_fixup_join(); /* do not scan or patch RAM while saving or restoring it */
}

static void start_sleep_monitor(void) {
    pthread_t t;
    hv_vm_end_boot_watch();
    if (getenv("HV_SLEEP_LOG") && board.rtc)
        fprintf(stderr, "hengevm: sleep: PL031 MR %u (now %u); AVP RTC alarm %#llx control %#llx ints %#llx\n",
                board.rtc->mr, (uint32_t)(time(NULL) + board.rtc->offset), (unsigned long long)board.avp_rtc[7],
                (unsigned long long)board.avp_rtc[3], (unsigned long long)board.avp_rtc[4]);
    fprintf(stderr, "hengevm: asleep: the CPUs are stopped and the devices are held; waiting for a wake source\n");
    if (pthread_create(&t, NULL, sleep_monitor, NULL) == 0) pthread_detach(t);
    else {
        fprintf(stderr, "hengevm: sleep: cannot start the wake thread\n");
        if (hv_vm_continue(NULL) != 0) sleep_stopped(atomic_load(&host_stop));
    }
}

int hv_vm_finish_pause(void) {
    stop_kicker();
    for (int i = 1; i < ncpus; i++)
        if (secondary_started[i]) pthread_join(secondary_threads[i], NULL);
    if (kicker_started) pthread_join(kicker, NULL);
    kicker_started = 0;
    memset(secondary_started, 0, sizeof secondary_started);
    if (!all_saving()) return -1;
    /* A wake's time asleep the guest has not collected yet (no CPU_ON since): a save keeps it in the counter; another
       guest sleep keeps holding it for the next wake. */
    if (atomic_load(&cpus[0].halted) != HV_HALT_SLEEP) m.cntvoff -= hv_psci_take_held_jump();
    paused_counter = hv_counter() - m.cntvoff;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    paused_wall_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
    hv_virtio_blk_stop(board.root_blk);
    hv_virtio_blk_stop(board.aux_blk);
    hv_virtio_fs_stop(board.fs);
    if (sound_on) hv_audio_detach(); /* the host's player stops; the stream's state stays in the device */
    hv_pvg_lite_quiesce(board.pvg);
    hv_virtio_vt_quiesce(board.vt);
    hv_dev_lock(&m);
    int idle = hv_virtio_blk_idle(board.root_blk) && hv_virtio_blk_idle(board.aux_blk) && hv_virtio_fs_idle(board.fs);
    hv_dev_unlock(&m);
    if (!idle) fprintf(stderr, "hengevm: pause: disk or shared folder requests still in flight; it cannot be saved like this\n");
    pause_clean = idle;
    hv_vm_flush_disks();
    /* A host save can already be waiting on pause_cv. Publish guest sleep before waking that waiter. */
    if (atomic_load(&cpus[0].halted) == HV_HALT_SLEEP) {
        atomic_store(&wake_requested, 0);
        atomic_store(&sleep_save_status, 1);
        atomic_store(&sleeping, 1);
        stop_pointer();
    }
    set_pause_state(2);
    return 0;
}

int hv_vm_pause_clean(void) { return hv_vm_paused() && pause_clean; }

/* Where the guest's counter goes on from after a pause or a restore: as much later as the wall clock moved meanwhile, so
   its clock is right at once (macOS then also checks it with the network) -- the counter on a host (an iPhone asleep)
   stops for longer than the wall clock does. A jump of 10 minutes was seen to do no harm beyond what a Mac left alone
   that long does (its display goes off for being idle: hv_vm_start nudges the pointer after it). HV_RESUME_CLOCK=
   continuous: no time passes for the guest at all (its clock is then behind until macOS sets it, which can be hours). */
uint64_t hv_vm_resume_counter(uint64_t counter, int64_t wall_ns) {
    const char *how = getenv("HV_RESUME_CLOCK");
    if (how && !strcmp(how, "continuous")) return counter;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t gone = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec - wall_ns;
    if (getenv("HV_RESUME_SKEW")) gone += (int64_t)atoll(getenv("HV_RESUME_SKEW")) * 1000000000; /* testing: as if away longer */
    atomic_store(&nudge_after_start, 1);
    return gone > 0 ? counter + (uint64_t)gone / 125 * 3 : counter; /* 24 MHz: 3 ticks every 125 ns */
}
uint64_t hv_vm_paused_counter(void) { return paused_counter; }
int64_t hv_vm_paused_wall_ns(void) { return paused_wall_ns; }

int hv_vm_pause(void) {
    pthread_mutex_lock(&pause_mu);
    if (atomic_load(&sleeping)) {
        pthread_mutex_unlock(&pause_mu);
        return -1;
    }
    if (pause_state == 2) {
        pthread_mutex_unlock(&pause_mu);
        return 0;
    }
    if (pause_state == 3) {
        pthread_mutex_unlock(&pause_mu);
        return -1;
    }
    pause_state = 1;
    pthread_mutex_unlock(&pause_mu);
    atomic_store(&input_stopping, 1);
    hv_machine_halt(&m, HV_HALT_SAVE);
    pthread_mutex_lock(&pause_mu);
    while (pause_state == 1) pthread_cond_wait(&pause_cv, &pause_mu);
    int r = pause_state == 2 && !atomic_load(&sleeping) ? 0 : -1;
    pthread_mutex_unlock(&pause_mu);
    return r;
}

int hv_vm_sleeping(void) { return atomic_load(&sleeping); }

/* Any user input wakes a sleeping Mac: the input functions below call this before their input_stopping check. */
int hv_vm_wake_input(void) {
    if (!atomic_load(&sleeping)) return 0;
    atomic_store(&wake_requested, 1);
    return 1; /* device queues belong to the snapshot until the wake */
}

int hv_vm_paused(void) {
    pthread_mutex_lock(&pause_mu);
    int r = pause_state == 2;
    pthread_mutex_unlock(&pause_mu);
    return r;
}

void hv_vm_prepare_wake(uint64_t entry, uint64_t counter, int64_t wall_ns, int user_wake) {
    uint64_t resume_at = hv_vm_resume_counter(counter, wall_ns);
    if (entry && ncpus > 1 && !board.avp_rtc[3] && !board.avp_rtc[4]) {
        /* A kernel that never set up the AVP RTC (13.x, with ApplePL031RTC) counts no time asleep: on wake it
           restarts mach_absolute_time where it stopped, and takes the time slept from the RTC driver's monotonic
           clock, which ApplePL031RTC derives from that same timebase, so it is always 0 ("defaulting sleep time to
           zero"); the calendar fell behind by every sleep (issue #47 lab). 14.6.1 and later read the counter
           itself. So the counter resumes where it stopped and steps forward by the time asleep at the kernel's
           first CPU_ON, after its timebase restart: mach_absolute_time then carries the time asleep, as after a
           pause, and the calendar with it. */
        hv_psci_hold_counter_jump(resume_at - counter);
        resume_at = counter;
    }
    m.cntvoff = hv_counter() - resume_at;
    for (int i = 0; i < ncpus; i++) {
        cpus[i].cntvoff = m.cntvoff;
        atomic_store(&cpus[i].halted, HV_HALT_NONE);
    }
    if (entry) {
        /* A suspended CPU restarts at the reset vector XNU named (arm64_prepare_for_sleep is noreturn), in the reset
           state; the kernel's sleep token in its CPU data restores the context there. */
        uint64_t mpidr = cpus[0].mpidr;
        hv_cpu_reset_index(&cpus[0], &m, 0);
        cpus[0].mpidr = mpidr;
        cpus[0].pc = entry;
        wake_display_on_start = user_wake;
        atomic_store(&nudge_after_start, user_wake);
    }
}

int hv_vm_continue(const char *consume_save) {
    pthread_mutex_lock(&pause_mu);
    int paused = pause_state == 2;
    pthread_mutex_unlock(&pause_mu);
    if (!paused) return -1;
    if (cpu0_ours && primary_started && !pthread_equal(primary_thread, pthread_self())) {
        pthread_join(primary_thread, NULL);
        primary_started = 0;
    }
    int was_sleeping = atomic_load(&sleeping);
    int user_wake = atomic_exchange(&wake_requested, 0);
    hv_vm_prepare_wake(was_sleeping ? cpus[0].sleep_entry : 0, paused_counter, paused_wall_ns, user_wake);
    if (hv_virtio_blk_start(board.root_blk) || hv_virtio_blk_start(board.aux_blk) || hv_virtio_fs_start(board.fs)) {
        fprintf(stderr, "hengevm: resume: cannot restart storage workers\n");
        return -1; /* caller tears the machine down, keeping its last completed save */
    }
    if (sound_on) {
        hv_audio_attach(board.snd);
        hv_virtio_snd_resume(board.snd);
    }
    int r = hv_vm_start(cpu0_ours, exit_cb, consume_save);
    if (!r && was_sleeping) sleep_finish(1);
    return r;
}

static void *cpu0_thread(void *unused) {
    (void)unused;
    if (!worker_ready()) return NULL;
    hv_vm_cpu_qos();
    int r = hv_vm_run_cpu0();
    int halted = atomic_load(&cpus[0].halted);
    if ((halted == HV_HALT_SAVE || halted == HV_HALT_SLEEP) && hv_vm_finish_pause() == 0) {
        if (halted == HV_HALT_SLEEP) start_sleep_monitor();
        return NULL;
    }
    set_pause_state(3);
    /* Finish CPU activity before flushing or telling the UI the Mac stopped.
       CPU 0 can also leave for a fatal execution error. */
    hv_machine_halt(&m, HV_HALT_HOST);
    stop_kicker();
    for (int i = 1; i < ncpus; i++)
        if (secondary_started[i]) pthread_join(secondary_threads[i], NULL);
    if (kicker_started) pthread_join(kicker, NULL);
    kicker_started = 0;
    memset(secondary_started, 0, sizeof secondary_started);
    /* A DMA worker can still be writing after the guest CPUs have exited. */
    hv_virtio_blk_stop(board.root_blk);
    hv_virtio_blk_stop(board.aux_blk);
    hv_virtio_fs_stop(board.fs);
    hv_audio_detach();
    hv_vm_flush_disks();
    if (exit_cb) exit_cb(r);
    return NULL;
}

int hv_vm_start(int cpu0, void (*on_exit)(int reason), const char *consume_save) {
    exit_cb = on_exit;
    cpu0_ours = cpu0;
    int failure = -1;
    pthread_mutex_lock(&pause_mu);
    start_ok = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    m.cpu_became_active = wake_kicker;
    atomic_store(&kicker_stopped, 0);
    /* Publish all join handles before CPU 0 can reach its exit callback. */
    for (int i = 1; i < ncpus; i++) {
        secondary_started[i] = pthread_create(&secondary_threads[i], &attr, secondary_thread, &cpus[i]) == 0;
        if (!secondary_started[i]) goto failed;
    }
    kicker_started = pthread_create(&kicker, NULL, kicker_thread, NULL) == 0;
    if (!kicker_started) goto failed;
    if (cpu0) {
        primary_started = pthread_create(&primary_thread, &attr, cpu0_thread, NULL) == 0;
        if (!primary_started) goto failed;
    }
    /* A stop now targets the new CPUs. Keep Pause behind the worker gate until
       the wake has committed or failed, so it can never wait on a missing CPU. */
    atomic_store(&sleeping, 0);
    if (atomic_load(&host_stop)) goto failed;
    if (consume_save && unlink(consume_save) != 0) {
        perror("hengevm: cannot retire the saved Mac");
        failure = -2;
        goto failed;
    }
    pause_state = 0;
    atomic_store(&input_stopping, 0);
    start_ok = 1;
    pthread_mutex_unlock(&pause_mu);
    pthread_attr_destroy(&attr);
    return 0;
failed:
    pause_state = 3;
    pthread_cond_broadcast(&pause_cv);
    pthread_mutex_unlock(&pause_mu);
    pthread_attr_destroy(&attr);
    if (primary_started) pthread_join(primary_thread, NULL);
    primary_started = 0;
    for (int i = 1; i < ncpus; i++)
        if (secondary_started[i]) pthread_join(secondary_threads[i], NULL);
    memset(secondary_started, 0, sizeof secondary_started);
    if (kicker_started) pthread_join(kicker, NULL);
    kicker_started = 0;
    return failure;
}

void hv_vm_stop(void) {
    atomic_store(&host_stop, 1);
    if (!atomic_load(&sleeping)) hv_machine_halt(&m, HV_HALT_HOST);
}

void hv_vm_power_button(int ms) {
    if (hv_vm_wake_input()) return;
    if (!board.gpio) return;
    char how[160];
    hv_pl061_describe(board.gpio, how, sizeof how);
    fprintf(stderr, "hengevm: the power button, pressed for %d ms (the Mac's GPIO: %s)\n", ms, how);
    hv_pl061_set_input(board.gpio, HV_PL061_POWER_PIN, 1);
    hv_machine_wake(&m);
    usleep((useconds_t)ms * 1000);
    hv_pl061_set_input(board.gpio, HV_PL061_POWER_PIN, 0);
    hv_machine_wake(&m);
}

/* macOS's virtio mouse driver drops BTN_RIGHT, so the right button is a Control-click, with the right
   Control. The USB keyboard is read every 10 ms and the click goes over virtio, so Control goes down
   50 ms before the click and comes up 50 ms after it. The waits run on a serial queue that the pointer's
   moves and buttons all go through, so they stay in order and the caller (often the main thread) never
   waits. The guest's right Control and left button each have two owners, and stay down while either holds them. */
#define HID_RIGHT_CONTROL 0xe4
#define LINUX_KEY_RIGHTCTRL 97
static os_unfair_lock rctrl_lock = OS_UNFAIR_LOCK_INIT;
static int rctrl_user, rctrl_click;
static int left_user, left_click, left_sent; /* only the pointer queue touches these */

/* The Mac turns its display off after some idle minutes (2 on battery, devices/virtio_power.c). macOS takes a click
   or a key as activity that turns it on again, but not the virtio mouse's moves nor the trackpad's scrolling, which
   is what the iPad's pointer and two-finger scrolling send: so while the display is off, input from here first taps
   F20 on the USB keyboard (a key nothing uses), at most twice a second. */
static void wake_display(void) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (!pvg || !hv_pvg_lite_display_off(pvg)) return;
    static _Atomic uint64_t last;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), was = atomic_load(&last);
    if (now - was < NSEC_PER_SEC / 2 || !atomic_compare_exchange_strong(&last, &was, now)) return;
    hv_xhci_key(board.usb, HID_F20, 1); /* two reports, read in turn */
    hv_xhci_key(board.usb, HID_F20, 0);
}

static dispatch_queue_t pointer_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("henge.pointer", DISPATCH_QUEUE_SERIAL); });
    return q;
}

static void stop_pointer(void) {
    atomic_store(&input_stopping, 1);
    /* The bridge excludes new input. Finish a click already in progress and
       discard queued input before releasing the keyboard and mouse. */
    dispatch_sync(pointer_queue(), ^{
        left_user = left_click = left_sent = 0;
        os_unfair_lock_lock(&rctrl_lock);
        rctrl_user = rctrl_click = 0;
        os_unfair_lock_unlock(&rctrl_lock);
    });
}

static void rctrl_hold(int *owner, int down) {
    os_unfair_lock_lock(&rctrl_lock);
    *owner = down;
    hv_xhci_key(board.usb, HID_RIGHT_CONTROL, rctrl_user || rctrl_click);
    os_unfair_lock_unlock(&rctrl_lock);
}

void hv_vm_key(uint16_t code, int down) {
    if (hv_vm_wake_input()) return;
    hv_qos_input(&m);
    if (code == LINUX_KEY_RIGHTCTRL) rctrl_hold(&rctrl_user, down);
    else hv_xhci_key_linux(board.usb, code, down);
}

void hv_vm_key_hid(uint8_t usage, int down) {
    if (hv_vm_wake_input()) return;
    hv_qos_input(&m);
    if (usage == HID_RIGHT_CONTROL) rctrl_hold(&rctrl_user, down);
    else hv_xhci_key(board.usb, usage, down);
}

static void move_now(void *ctx) {
    if (atomic_load(&input_stopping)) return;
    int64_t packed = (int64_t)(intptr_t)ctx;
    int32_t dx = (int32_t)(packed >> 32), dy = (int32_t)packed;
    /* Always both axes. macOS's virtio mouse keeps the last value of an axis a report leaves out,
       so a report without X or Y moved the pointer by the previous amount again (the pointer kept drifting the
       last way it went while a page scrolled). */
    const HvInputEvent report[] = {
        {HV_EV_REL, HV_REL_X, (uint32_t)dx}, {HV_EV_REL, HV_REL_Y, (uint32_t)dy}, {HV_EV_SYN, 0, 0}
    };
    hv_virtio_input_send_events(board.mouse, report, 3);
}

void hv_vm_mouse_move(int dx, int dy) {
    if (hv_vm_wake_input()) return;
    hv_qos_pointer(&m);
    wake_display();
    int64_t packed = (int64_t)((uint64_t)(uint32_t)dx << 32 | (uint32_t)dy);
    dispatch_async_f(pointer_queue(), (void *)(intptr_t)packed, move_now);
}

/* Include both zero deltas on a stationary click or scroll, as for motion above. */
static void mouse_action(uint16_t type, uint16_t code, int value) {
    const HvInputEvent report[] = {
        {HV_EV_REL, HV_REL_X, 0}, {HV_EV_REL, HV_REL_Y, 0}, {type, code, (uint32_t)value}, {HV_EV_SYN, 0, 0}
    };
    hv_virtio_input_send_events(board.mouse, report, 4);
}

static void left_update(void) {
    int down = left_user || left_click;
    if (down == left_sent) return;
    left_sent = down;
    mouse_action(HV_EV_KEY, HV_BTN_LEFT, down);
}

static void button_now(void *ctx) {
    if (atomic_load(&input_stopping)) return;
    intptr_t v = (intptr_t)ctx;
    int button = (int)(v >> 1), down = (int)(v & 1);
    if (button == 0) {
        left_user = down;
        left_update();
    } else if (button == 1 && down != left_click) {
        if (down) {
            rctrl_hold(&rctrl_click, 1);
            usleep(50000);
        }
        left_click = down;
        left_update();
        if (!down) {
            usleep(50000);
            rctrl_hold(&rctrl_click, 0);
        }
    } else if (button == 2) {
        mouse_action(HV_EV_KEY, HV_BTN_MIDDLE, down);
    }
}

void hv_vm_mouse_button(int button, int down) {
    if (hv_vm_wake_input()) return;
    hv_qos_input(&m);
    wake_display();
    if (button < 0 || button > 2) return;
    dispatch_async_f(pointer_queue(), (void *)(intptr_t)(button << 1 | !!down), button_now);
}

/* The guest takes a wheel event as 8 bits: -200 arrives as +56, the wrong way. So big moves go in pieces. */
static void wheel(uint16_t axis, int amount) {
    while (amount) {
        int piece = amount > 100 ? 100 : amount < -100 ? -100 : amount;
        mouse_action(HV_EV_REL, axis, piece);
        amount -= piece;
    }
}

/* The wheel goes through the pointer queue too, so its events stay in order with motion and buttons. */
static void wheel_now(void *ctx) {
    if (atomic_load(&input_stopping)) return;
    int64_t packed = (int64_t)(intptr_t)ctx;
    wheel((uint16_t)(packed & 0xffff), (int32_t)(packed >> 32));
}
static void wheel_async(uint16_t axis, int amount) {
    if (hv_vm_wake_input()) return;
    hv_qos_input(&m);
    wake_display();
    int64_t packed = (int64_t)((uint64_t)(uint32_t)amount << 32 | axis);
    dispatch_async_f(pointer_queue(), (void *)(intptr_t)packed, wheel_now);
}
void hv_vm_mouse_wheel(int dy) { wheel_async(HV_REL_WHEEL, dy); }
void hv_vm_mouse_hwheel(int dx) { wheel_async(HV_REL_HWHEEL, dx); }

void hv_vm_scroll_step(int dx, int dy) {
    if (hv_vm_wake_input()) return;
    hv_scroll_trace_input();
    hv_qos_input(&m);
    wake_display();
    /* The pointer queue orders wheel steps with clicks. A delayed click can hold
       the queue for 50 ms; discard steps older than one wheel interval. */
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    dispatch_async(pointer_queue(), ^{
        if (!atomic_load(&input_stopping) && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - now < NSEC_PER_SEC / 24)
            hv_virtio_input_scroll_step(board.mouse, dx, dy);
    });
}

void hv_vm_touch(int id, int phase, int x, int y, uint32_t ts_ms) {
    if (hv_vm_wake_input()) return;
    hv_qos_input(&m);
    wake_display();
    if (x < 0) x = 0;
    if (x > HV_TP_SENSOR_X) x = HV_TP_SENSOR_X;
    if (y < 0) y = 0;
    if (y > HV_TP_SENSOR_Y) y = HV_TP_SENSOR_Y;
    hv_xhci_touch(board.usb, id, phase, x, y, ts_ms);
}

void hv_vm_touch_frame(uint32_t ts_ms) { if (!hv_vm_wake_input()) hv_xhci_touch_frame(board.usb, ts_ms); }

void hv_vm_scroll_pair(int id, int phase, int left, int right, int y, uint32_t ts_ms) {
    if (hv_vm_wake_input()) return;
    if (phase != 2) hv_scroll_trace_input(); /* 2: the fingers lift */
    hv_qos_input(&m);
    wake_display();
    hv_xhci_scroll_pair(board.usb, id, phase, left, right, y, ts_ms);
}

void hv_vm_touch_button(int down) {
    if (hv_vm_wake_input()) return;
    hv_qos_input(&m);
    wake_display();
    hv_xhci_touch_button(board.usb, down);
}

void hv_vm_pointer_at(double x, double y) {
    if (hv_vm_wake_input()) return;
    hv_qos_pointer(&m);
    wake_display();
    hv_xhci_pointer(board.usb, (int)(x * HV_PTR_MAX + 0.5), (int)(y * HV_PTR_MAX + 0.5));
}

void hv_vm_mouse_counts(uint64_t *queued, uint64_t *delivered, uint64_t *dropped, uint32_t *waiting, uint32_t *buffers) {
    hv_virtio_input_counts(board.mouse, queued, delivered, dropped, waiting, buffers);
}

int hv_vm_pointer(int *x, int *y) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    const uint8_t *page = pvg ? hv_pvg_lite_display_page(pvg) : NULL;
    if (!page) return -1;
    uint32_t at = *(const volatile uint32_t *)(page + 0xe00);
    if (at == 0xffffffff) return -1;
    *x = (int)(at & 0xffff), *y = (int)(at >> 16);
    return 0;
}

int hv_vm_snapshot(uint8_t *bgra, int width, int height) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (!pvg || width <= 0 || height <= 0) return -1;
    return hv_pvg_lite_snapshot(pvg, bgra, (uint32_t)width, (uint32_t)height);
}
