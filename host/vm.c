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
#include <math.h>
#include <sys/ucontext.h>
#include <stdio.h>
#include <sys/mman.h>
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
#include "guest_clock.h"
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
enum { AWAKE, ASLEEP, WAKING };
static _Atomic int sleeping, wake_requested, wake_allowed; /* guest PSCI SYSTEM_SUSPEND */
static _Atomic(const char *) last_wake; /* literal, published at the worker gate */
static const char *pending_wake;
static _Atomic int host_stop, sleep_save_enabled, sleep_save_status;
static char sleep_path[PATH_MAX], sleep_ident[1024]; /* immutable after publication, until VM destruction */
static void stop_input(int release);
static pthread_rwlock_t input_lock = PTHREAD_RWLOCK_INITIALIZER;
/* UI display changes may arrive before or during the background machine creation. */
static os_unfair_lock display_lock = OS_UNFAIR_LOCK_INIT;
static CFTypeRef display_layer;
static int display_layer_set;
static _Atomic(HvPvgLite *) display_pvg; /* published only when the board is ready */
static HvWayland *display_wayland; /* guarded by display_lock */
static HvDisk disk = {.fd = -1, .wfd = -1, .rfd = -1}, aux = {.fd = -1, .wfd = -1, .rfd = -1};
static int machine_created, signals_installed;
static uint64_t boot_args_offset = UINT64_MAX;
static double boot_last_scan;
static int prefault_pending;
static int net_on;
static int dt_fixup_on, dt_fixup_pending;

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
static const char *pause_problem; /* published with pause_state under pause_mu */
static uint64_t paused_counter; /* the guest's virtual counter when its CPUs stopped */
static int64_t paused_wall_ns;  /* and the wall clock then */
static _Atomic int nudge_after_start; /* resumed: tell the guest someone is here as soon as it runs */
/* The Mac's date after a long pause (hv_vm_resume_counter, clock_fix_step). Under clock_mu: */
static pthread_mutex_t clock_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t clock_behind_ns; /* how far the Mac's date is behind since its counter went on where it stopped */
static uint64_t clock_run;      /* a new number ends the steps of an earlier resume */
static uint64_t clock_from;     /* host uptime (ns) when the CPUs started */
static int clock_link_down;
static int64_t clock_fix_cancel(void);
static void clock_fix_start(void);
static int wake_display_on_start; /* set while all CPUs and the previous kicker are stopped */

HvMachine *hv_vm_machine(void) { return &m; }
HvVmapple *hv_vm_board(void) { return &board; }
HvCpu *hv_vm_cpu(int index) { return index >= 0 && index < ncpus ? &cpus[index] : NULL; }
int hv_vm_ncpus(void) { return ncpus; }

/* Read the boot_args video fields once. Firmware can replace the record
   while the progress bar is visible, including after a successful lookup. */
static int boot_frame_at(HvBootDisplay *d, uint64_t off) {
    uint64_t size = board.ram_size, q[11];
    if (off >= size || sizeof q > size - off) return -1;
    memcpy(q, board.ram + off, sizeof q);
    uint16_t revision = (uint16_t)q[0], version = (uint16_t)(q[0] >> 16);
    if (revision < 2 || revision > 3 || version < 1 || version > 3 ||
        q[1] >> 40 != 0xfffffe || q[2] < VMAPPLE_MEM || q[2] - VMAPPLE_MEM >= size || !q[3] || q[3] > size)
        return -1;
    uint64_t base = q[5], row = q[7], w = q[8], h = q[9], depth = q[10];
    if (w < 320 || w > 8192 || h < 200 || h > 8192 || row < w * 4 || row > 65536 || (depth & 0xff) != 32)
        return -1;
    if (base < VMAPPLE_MEM || base - VMAPPLE_MEM >= size || row * h > size - (base - VMAPPLE_MEM)) return -1;
    boot_args_offset = off;
    d->pixels = board.ram + (base - VMAPPLE_MEM);
    d->width = (uint32_t)w, d->height = (uint32_t)h, d->stride = (uint32_t)row;
    return 0;
}

static int find_boot_frame(HvBootDisplay *d) {
    if (!board.ram) return -1;
    if (!boot_frame_at(d, boot_args_offset) || !boot_frame_at(d, hv_dt_fixup_boot_offset())) return 0;
    /* Installers have no identity scan. Look for the record on populated
       pages only. Reading each empty page allocates up to 1 GiB of RAM
       just to discover there is no progress bar yet. */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = ts.tv_sec + ts.tv_nsec * 1e-9;
    if (boot_last_scan && now - boot_last_scan < 2) return -1;
    boot_last_scan = now;
    uint64_t limit = board.ram_size < (1ull << 30) ? board.ram_size : 1ull << 30;
    size_t page = (size_t)getpagesize();
    char *seen = malloc((limit + page - 1) / page);
    int result = -1;
    if (seen && !mincore(board.ram, limit, seen)) {
        for (uint64_t off = 0; off < limit; off += 0x4000) {
            if (!(seen[off / page] & (MINCORE_INCORE | MINCORE_PAGED_OUT))) continue;
            if (!boot_frame_at(d, off)) { result = 0; break; }
        }
    }
    free(seen);
    return result;
}

int hv_vm_boot_display(HvBootDisplay *d) {
    if (board.linux_guest) {
        d->pixels = board.ram + HV_LINUX_FB_OFFSET;
        d->width = HV_LINUX_WIDTH;
        d->height = HV_LINUX_HEIGHT;
        d->stride = HV_LINUX_WIDTH * 4;
        return 0;
    }
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (!pvg) return -1;
    const uint8_t *frame;
    uint32_t fw, fh;
    if (hv_pvg_lite_frame(pvg, &frame, &fw, &fh) == 0) {
        d->pixels = frame;
        d->width = fw, d->height = fh, d->stride = fw * 4;
        return 0;
    }
    /* The on-device and external views may both be waiting for this frame. */
    static atomic_flag looking = ATOMIC_FLAG_INIT;
    if (atomic_flag_test_and_set(&looking)) return -1;
    int result = find_boot_frame(d);
    atomic_flag_clear(&looking);
    return result;
}
void hv_vm_set_poll(void (*poll)(void)) { extra_poll = poll; }

const char *hv_vm_reason_name(int r) {
    switch (r) {
    case HV_VM_EXIT_DISK: return "henge-ngx couldn’t finish writing the guest disk. Check available storage before starting it again";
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

void hv_vm_set_arch_layer(void *layer) {
    os_unfair_lock_lock(&display_lock);
    hv_wayland_set_layer(display_wayland, layer);
    os_unfair_lock_unlock(&display_lock);
}

int hv_vm_arch_metal(void) {
    os_unfair_lock_lock(&display_lock);
    int active = hv_wayland_active(display_wayland);
    os_unfair_lock_unlock(&display_lock);
    return active;
}

uint64_t hv_vm_gpu_frames(void) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    return pvg ? hv_pvg_lite_gpu_frames(pvg) : 0;
}

int hv_vm_display_off(void) {
    return hv_pvg_lite_display_off(atomic_load_explicit(&display_pvg, memory_order_acquire));
}

static int create_mac(const HvVmConfig *c, char *err, size_t errlen) {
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
    prefault_pending = board.ram_fd >= 0;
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
    /* Start the scan with the CPUs. A file restore is still about to
       populate their RAM and must be the only writer during that time. */
    dt_fixup_pending = dt_fixup_on;
    const char *sv = getenv("HV_SIP");
    /* HV_SIP_NO_LIVE (lab): set the value in the boot tree only (with HV_SIP_DT=1), leaving the kernel's live
       csr_config alone, so a boot shows which value the boot path delivered. See docs/sip-off.md. */
    csr_want = sv && *sv && !getenv("HV_SIP_NO_LIVE");
    csr_value = csr_want ? ((uint32_t)strtoull(sv, NULL, 0) & ~0x10u) : 0; /* the kernel strips AppleInternal */
    csr_va = csr_pa = csr_pa_vbar = 0;
    csr_scan_vbar = csr_scan_off = 0;
    csr_scan_done = csr_scan_logged = csr_dbg = 0;
    return 0;
}

int hv_vm_create(const HvVmConfig *c, char *err, size_t errlen) {
    if (machine_created) return fail(err, errlen, "The previous machine has not been released.");
    if (primary_started) {
        pthread_join(primary_thread, NULL);
        primary_started = 0;
    }
    int is_linux = c->linux_image || c->linux_dtb;
    if (is_linux && (!c->linux_image || !c->linux_dtb || !c->disk || c->rom || c->aux || c->installer))
        return fail(err, errlen, "Omarchy needs its own disk, kernel and device tree.");
    if (is_linux && !hv_linux_resources_valid(c->ram_mb, c->ncpus))
        return fail(err, errlen, "Choose 1–4 CPUs and 2–16 GB of memory for Omarchy.");
    if (!is_linux && (!c->rom || !c->disk || !c->aux)) return fail(err, errlen, "The ROM, disk and auxiliary storage are all needed.");
    atomic_store(&host_stop, 0);
    atomic_store(&sleep_save_enabled, 0);
    atomic_store(&sleep_save_status, 0);
    atomic_store(&sleeping, AWAKE);
    atomic_store(&wake_allowed, 1);
    pending_wake = NULL;
    atomic_store(&last_wake, NULL);
    atomic_store(&wake_requested, 0);
    atomic_store(&nudge_after_start, 0);
    wake_display_on_start = 0;
    hv_psci_take_held_jump(); /* no pending clock adjustment can cross machines */
    hv_guest_clock_reset();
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
    if (is_linux) {
        uint16_t magic = 0;
        if (disk.size < (8ull << 30) || hv_disk_read(&disk, 1024 + 56, &magic, sizeof magic) || magic != 0xef53)
            return fail(err, errlen, "The Omarchy disk has no recognizable ext4 filesystem. The disk was left unchanged.");
        /* Grow the validated, open image before virtio reads its capacity. The
           installer ships 8 GiB and the updater needs 10 GiB free. Only the
           length changes here. The guest extends ext4 on the next mount. */
        const uint64_t capacity = 64ull << 30;
        if (disk.size < capacity) {
            if (ftruncate(disk.fd, capacity) || fsync(disk.fd))
                return fail(err, errlen, "Cannot expand the Omarchy disk. Check free storage on this device and try again.");
            disk.size = capacity;
        }
    }
    if (!is_linux && hv_disk_open(&aux, c->aux, c->aux_offset ? c->aux_offset : 16384, 0) != 0)
        return fail(err, errlen, "Cannot open the auxiliary storage.");
    size_t jit = c->jit_bytes ? c->jit_bytes : (size_t)768 << 20;
    int r = c->jit_rx ? hv_machine_init_jit(&m, c->jit_rx, c->jit_rw, jit) : hv_machine_init(&m, jit);
    if (r != 0) return fail(err, errlen, "Cannot set up the JIT region.");
    m.log = c->log;
    hv_scroll_trace_setup(&m);
    m.gen_checks = getenv("HV_JIT_POISON") != NULL;
    if (getenv("HV_SLOW_MEM")) m.slow_mem = 1; /* debugging: every load and store through the helper */
    ncpus = c->ncpus < 1 ? 1 : c->ncpus > HV_MAX_CPUS ? HV_MAX_CPUS : c->ncpus;
    m.big_lock_on = ncpus > 1 && getenv("HV_BIG_LOCK"); /* debugging: one CPU in guest code at a time */
    if (is_linux) {
        HvCfgParams cfg = {.nr_cpus = (uint32_t)ncpus, .linux_guest = 1, .linux_share = c->linux_share,
                           .omit_sound_device = c->omit_sound_device};
        const uint8_t mac[6] = {0x02, 0x48, 0x45, 0x4e, 0x47, 0x45};
        if (hv_vmapple_create(&board, &m, cpus, c->ram_mb << 20, &disk, NULL, &cfg, mac) != 0)
            return fail(err, errlen, "Cannot allocate the Omarchy machine. Try reducing its memory in Machines.");
        prefault_pending = dt_fixup_on = dt_fixup_pending = csr_want = 0;
        int boot = hv_vmapple_boot_linux(&board, c->linux_image, c->linux_dtb, c->linux_initrd);
        if (boot == HV_LINUX_INCOMPATIBLE_TREE)
            return fail(err, errlen, "This Omarchy device tree cannot change CPU or memory settings. Choose 2 CPUs and 2 GB in Machines.");
        if (boot) return fail(err, errlen, "Cannot load the Omarchy kernel or device tree.");
    } else if (create_mac(c, err, errlen) != 0) {
        return -1;
    }
    if (board.net && !c->no_net) {
        if (hv_net_attach(&m, board.net, !is_linux) != 0) fprintf(stderr, "hengevm: user-mode network unavailable\n");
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
    display_wayland = board.wayland;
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
    display_wayland = NULL;
    os_unfair_lock_unlock(&display_lock);
    stop_input(0);
    clock_fix_cancel();
    hv_net_detach();
    net_on = 0;
    hv_audio_detach();
    /* The identity scan reads and writes guest RAM on its own thread until the GPU draws and vmm-present is cleared
       (about a minute): a Mac stopped before then still has it running. It must be gone before the RAM is. */
    hv_dt_fixup_join();
    dt_fixup_on = dt_fixup_pending = 0;
    hv_vmapple_destroy(&board);
    hv_scroll_trace_finish();
    hv_disk_close(&disk);
    hv_disk_close(&aux);
    hv_machine_free(&m);
    memset(cpus, 0, sizeof cpus);
    ncpus = 0;
    boot_args_offset = UINT64_MAX;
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
void hv_vm_link_flap(int down_ms) {
    if (!machine_created || !board.net) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        if (!machine_created || !board.net || hv_vm_paused()) return;
        hv_dev_lock(&m);
        hv_virtio_net_set_link(board.net, 0);
        hv_dev_unlock(&m);
        fprintf(stderr, "hengevm: network link down (after a resume)\n");
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)down_ms * (int64_t)NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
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

int hv_vm_flush_disks(void) {
    int root = hv_disk_flush(&disk);
    if (root) perror("hengevm: flushing the Mac's disk");
    int nvram = aux.fd < 0 ? 0 : hv_disk_flush(&aux);
    if (nvram) perror("hengevm: flushing auxiliary storage");
    return root || nvram ? -1 : 0;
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

/* A sleeping Mac has no running CPU. The wake thread waits for input, a
   real alarm deadline or an explicit stop, with no periodic polling. */
static double mono_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void start_sleep_monitor(void);
static void sleep_finish(int result);

static void notify_sleep_monitor(void) {
    pthread_mutex_lock(&pause_mu);
    pthread_cond_broadcast(&pause_cv);
    pthread_mutex_unlock(&pause_mu);
}

void hv_vm_allow_wake(int allowed) {
    pthread_mutex_lock(&pause_mu);
    atomic_store(&wake_allowed, !!allowed);
    pthread_cond_broadcast(&pause_cv);
    pthread_mutex_unlock(&pause_mu);
}

const char *hv_vm_last_wake(void) { return atomic_load(&last_wake); }

void hv_vm_set_sleep_save(const char *path, const char *ident) {
    if (atomic_load(&sleep_save_enabled)) return;
    if (strlcpy(sleep_path, path, sizeof sleep_path) >= sizeof sleep_path ||
        strlcpy(sleep_ident, ident, sizeof sleep_ident) >= sizeof sleep_ident) {
        atomic_store(&sleep_save_enabled, -1);
        return;
    }
    atomic_store(&sleep_save_enabled, 1);
    /* A very early sleep can beat the UI publishing the path. */
    if (atomic_load(&sleeping)) notify_sleep_monitor();
}

int hv_vm_sleep_save_status(void) {
    if (!atomic_load(&sleeping)) return 0;
    int enabled = atomic_load(&sleep_save_enabled);
    return enabled > 0 ? atomic_load(&sleep_save_status) : enabled;
}

/* Normal CPU exit goes through cpu0_thread. Here CPU 0 has already exited, so the monitor
   must release the bridge too. Never run on after a failed attempt to retire a save. */
static void sleep_stopped(int requested) {
    if (requested) atomic_store(&cpus[0].halted, HV_HALT_HOST);
    set_pause_state(3); /* no CPU remains to service a racing background Pause */
    atomic_store(&sleeping, AWAKE);
    sleep_finish(-1);
    if (exit_cb) exit_cb(hv_vm_flush_disks() ? HV_VM_EXIT_DISK : HV_EXIT_HALT);
}

static void *sleep_monitor(void *unused) {
    (void)unused;
    double t0 = mono_s();
    const char *st = getenv("HV_SLEEP_TIMEOUT");
    double timeout = st ? atof(st) : 0;
    int retry = 0;
    for (;;) {
        pthread_mutex_lock(&pause_mu);
        if (pause_state != 2) {
            pthread_mutex_unlock(&pause_mu);
            return NULL;
        }
        if (atomic_load(&host_stop)) {
            pthread_mutex_unlock(&pause_mu);
            sleep_stopped(1);
            return NULL;
        }
        /* Never retire the recovery file to start an unattended GPU in an
           inactive scene. A background Pause racing a committed wake waits
           for the new CPU at the start gate. */
        int allowed = atomic_load(&wake_allowed);
        double elapsed = mono_s() - t0;
        const char *reason = atomic_load(&wake_requested) ? "input" :
                             retry ? NULL : hv_pl031_alarm_pending(board.rtc) ? "RTC alarm" :
                             timeout > 0 && elapsed >= timeout ? "HV_SLEEP_TIMEOUT" : NULL;
        if (allowed && reason) {
            const char *save = hv_vm_sleep_save_status() == 2 ? sleep_path : NULL;
            pending_wake = reason;
            atomic_store(&sleeping, WAKING);
            pthread_mutex_unlock(&pause_mu);
            fprintf(stderr, "hengevm: wake: %s after %.3f s asleep\n", reason, elapsed);
            if (!hv_vm_continue(save)) return NULL;
            if (!save && hv_vm_sleeping() && !atomic_load(&host_stop)) {
                /* A failed automatic wake must not loop on a due alarm. */
                retry = 1;
                fprintf(stderr, "hengevm: wake failed, retaining memory until the next input\n");
                continue;
            }
            sleep_stopped(atomic_load(&host_stop));
            return NULL;
        }
        if (hv_vm_sleep_save_status() == 1) {
            pthread_mutex_unlock(&pause_mu);
            /* Saving here, with every CPU and the GPU already stopped, serializes publication
               with all wake sources. Input can still interrupt the write between batches. */
            char error[256];
            int rc = hv_snapshot_save_interruptible(sleep_path, sleep_ident, ^int{
                return atomic_load(&host_stop) || (atomic_load(&wake_allowed) &&
                       (atomic_load(&wake_requested) || hv_pl031_alarm_pending(board.rtc)));
            }, NULL, error, sizeof error);
            /* The app can leave the foreground after input interrupts the
               writer and before wake commits. Keep the save pending then,
               so the inactive Mac still gets a recovery file. */
            if (rc == 1) continue;
            atomic_store(&sleep_save_status, rc ? -1 : 2);
            fprintf(stderr, "hengevm: sleep: %s\n", rc ? error : "saved for recovery");
            continue;
        }
        /* The guest cannot change its alarm while its CPUs are stopped. */
        int rtc = board.rtc && board.rtc->mr;
        if (!allowed || retry || (!rtc && !(timeout > 0))) {
            pthread_cond_wait(&pause_cv, &pause_mu);
        } else {
            struct timespec until = {0};
            if (timeout > 0) {
                clock_gettime(CLOCK_REALTIME, &until);
                double left = timeout - elapsed;
                until.tv_sec += (time_t)left;
                until.tv_nsec += (long)((left - (time_t)left) * 1e9);
                if (until.tv_nsec >= 1000000000) until.tv_sec++, until.tv_nsec -= 1000000000;
            }
            if (rtc) {
                time_t alarm = (time_t)board.rtc->mr - board.rtc->offset;
                if (!(timeout > 0) || alarm <= until.tv_sec) until = (struct timespec){alarm, 0};
            }
            pthread_cond_timedwait(&pause_cv, &pause_mu, &until);
        }
        pthread_mutex_unlock(&pause_mu);
    }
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

int hv_vm_boot_watch_complete(void) {
    /* A delayed follow-up can still be pending after the first frame. */
    return !dt_fixup_on && !dt_fixup_pending;
}

void hv_vm_end_boot_watch(void) {
    /* The tree watcher re-patches every millisecond until the first frame shown on a display layer, or for 120 s. A
       Mac asleep took its tree long ago; without this, a sleep within two minutes of a boot with no layer (the lab's
       CLI, issue #47) cost about 2 % of a core until the watcher gave up. */
    if (dt_fixup_on && !dt_fixup_pending) hv_dt_fixup_stop_asleep();
    dt_fixup_on = 0;
    dt_fixup_pending = 0;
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
        /* A thread shortage is a particularly bad time to abandon RAM.
           This exiting CPU can do the same work, including the recovery save. */
        fprintf(stderr, "hengevm: sleep: monitoring on the original thread\n");
        if (cpu0_ours) {
            pthread_detach(pthread_self());
            primary_started = 0;
        }
        sleep_monitor(NULL);
    }
}

int hv_vm_finish_pause(void) {
    stop_kicker();
    hv_vmapple_stop_prefault(&board);
    for (int i = 1; i < ncpus; i++)
        if (secondary_started[i]) pthread_join(secondary_threads[i], NULL);
    if (kicker_started) pthread_join(kicker, NULL);
    kicker_started = 0;
    memset(secondary_started, 0, sizeof secondary_started);
    if (!all_saving()) return -1;
    stop_input(1);
    dt_fixup_pending = hv_dt_fixup_pause();
    /* A wake's time asleep the guest has not collected yet (no CPU_ON since): a save keeps it in the counter; another
       guest sleep keeps holding it for the next wake. */
    if (atomic_load(&cpus[0].halted) != HV_HALT_SLEEP) m.cntvoff -= hv_psci_take_held_jump();
    int64_t behind = clock_fix_cancel();
    m.cntvoff -= __atomic_exchange_n(&m.counter_jump, 0, __ATOMIC_SEQ_CST);
    paused_counter = hv_counter() - m.cntvoff;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    paused_wall_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec - behind; /* the Mac's own date, if still behind */
    hv_virtio_blk_stop(board.root_blk);
    hv_virtio_blk_stop(board.aux_blk);
    hv_virtio_fs_stop(board.fs);
    if (sound_on) hv_audio_detach(); /* the host's player stops; the stream's state stays in the device */
    int gpu = hv_pvg_lite_quiesce(board.pvg);
    hv_wayland_drain(board.wayland);
#ifdef HENGE_VULKAN
    hv_arch_vulkan_drain(board.arch_vulkan);
#endif
    hv_virtio_vt_quiesce(board.vt);
    hv_dev_lock(&m);
    int idle = hv_virtio_blk_idle(board.root_blk) && hv_virtio_blk_idle(board.aux_blk) && hv_virtio_fs_idle(board.fs);
    hv_dev_unlock(&m);
    /* A failed flush or GPU copy can still resume in memory. Publishing that RAM
       to disk and releasing the live machine would lose the only complete copy. */
    int flush = hv_vm_flush_disks();
    pause_problem = !idle ? "The Mac still has disk or shared folder requests in progress." :
                    flush ? "henge-ngx couldn’t finish writing the Mac’s disks. Check free space and try again." :
                    gpu ? "henge-ngx couldn’t save the Mac’s graphics. Try pausing again in the foreground." : NULL;
    if (pause_problem) fprintf(stderr, "hengevm: pause: %s\n", pause_problem);
    /* A host save can already be waiting on pause_cv. Publish guest sleep before waking that waiter. */
    if (atomic_load(&cpus[0].halted) == HV_HALT_SLEEP) {
        atomic_store(&wake_requested, 0);
        atomic_store(&sleep_save_status, 1);
        atomic_store(&sleeping, ASLEEP);
    }
    set_pause_state(2);
    return 0;
}

const char *hv_vm_save_problem(void) {
    pthread_mutex_lock(&pause_mu);
    const char *problem = pause_state == 2 ? pause_problem : "The Mac is not paused.";
    pthread_mutex_unlock(&pause_mu);
    return problem;
}

/* Where the guest's counter goes on from after a pause or a restore: as much later as the wall clock moved meanwhile, so
   its clock is right at once (macOS then also checks it with the network) -- the counter on a host (an iPhone asleep)
   stops for longer than the wall clock does. A jump of 10 minutes was seen to do no harm beyond what a Mac left alone
   that long does (its display goes off for being idle: hv_vm_start nudges the pointer after it).

   A longer one does harm: a Mac's counter stops while it sleeps, so macOS never sees such a jump, and every periodic
   timer runs once for each period it missed. After 26 hours that was about 80 s of CPU time in the first 30 s, most of
   it audioclocksyncd's. So after CLOCK_STEADY_S or more the counter goes on where it stopped, as after a sleep, and
   the date follows a moment later: hv_vm_prepare_wake and clock_fix_step. HV_RESUME_CLOCK=jump: always move the counter;
   continuous: no time passes for the guest at all (its clock is then behind until macOS sets it, which can be hours). */
enum { CLOCK_STEADY_S = 600, CLOCK_DOWN_MS = 300, CLOCK_UP_MS = 1800, CLOCK_STEP_MS = 250, CLOCK_GIVE_UP_S = 20, CLOCK_PART_S = 2700,
       CLOCK_LAST_S = 30, CLOCK_NEAR_S = 30 };

static int resume_clock_is(const char *what) {
    const char *how = getenv("HV_RESUME_CLOCK");
    return how && !strcmp(how, what);
}

uint64_t hv_vm_resume_counter(uint64_t counter, int64_t wall_ns) {
    if (resume_clock_is("continuous")) return counter;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t gone = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec - wall_ns;
    if (getenv("HV_RESUME_SKEW")) gone += (int64_t)atoll(getenv("HV_RESUME_SKEW")) * 1000000000; /* testing: as if away longer */
    atomic_store(&nudge_after_start, 1);
    return gone > 0 ? counter + (uint64_t)gone / 125 * 3 : counter; /* 24 MHz: 3 ticks every 125 ns */
}
uint64_t hv_vm_paused_counter(void) { return paused_counter; }
int64_t hv_vm_paused_wall_ns(void) { return paused_wall_ns; }

/* The steps after the CPUs started with their counter where it stopped. macOS sets its date itself, with no more rights
   than any Mac's network has: pull the cable and put it back. Then apsd connects to Apple again and passes the time it
   gets there to timed, and timed asks a time server if its own estimate is old, which guest_clock.c answers (it works
   offline). Left alone, timed would do either only every 15 minutes or so. In the lab the date was right 2.4 s after
   the start.

   With the iPad offline neither happens: timed waits for its next check, some 40 minutes away by the Mac's own clock.
   So after CLOCK_GIVE_UP_S move the counter on by CLOCK_PART_S, which makes that check due and costs little. If the
   date is still behind at CLOCK_LAST_S (Set time automatically is off, say), move it on by all the rest: late, but no
   worse than at the start. */
static int64_t clock_error_ns(void) { /* the Mac's date less the right one; INT64_MIN: cannot tell */
    int64_t date;
    if (hv_guest_clock_read(&m, &date)) return INT64_MIN;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return date - (int64_t)now.tv_sec * 1000000000 - now.tv_nsec;
}

static void clock_set_link(int up) { /* clock_mu held */
    clock_link_down = !up;
    hv_dev_lock(&m);
    hv_virtio_net_set_link(board.net, up);
    hv_dev_unlock(&m);
}

static void clock_fix_step(uint64_t run, int link) { /* link: 0 not pulled yet, 1 out, 2 back in, 3 and the first part moved on */
    int jumped = 0;
    pthread_mutex_lock(&clock_mu);
    if (run != clock_run || !clock_behind_ns) {
        pthread_mutex_unlock(&clock_mu);
        return;
    }
    uint64_t ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - clock_from) / NSEC_PER_MSEC;
    if (link == 0 && ms >= CLOCK_DOWN_MS) clock_set_link(0), link = 1;
    else if (link == 1 && ms >= CLOCK_UP_MS) clock_set_link(1), link = 2;
    int64_t off = clock_error_ns(), part = CLOCK_PART_S * (int64_t)NSEC_PER_SEC;
    int asked = hv_guest_clock_served(), near = off != INT64_MIN && llabs(off) < CLOCK_NEAR_S * (int64_t)NSEC_PER_SEC;
    int late = ms >= (uint64_t)(link == 3 ? CLOCK_LAST_S : CLOCK_GIVE_UP_S) * 1000;
    if (near || (late && off == INT64_MIN && asked)) {
        fprintf(stderr, "hengevm: clock: the Mac's date is right %.1f s after the resume (%d time requests answered here)\n", ms / 1e3, asked);
        clock_behind_ns = 0;
    } else if (late) {
        if (link == 3 || part > clock_behind_ns) part = clock_behind_ns;
        fprintf(stderr, "hengevm: clock: the Mac did not set its date in %.0f s (%d time requests answered here): moving its counter on by %.2f h\n",
                ms / 1e3, asked, (double)part / 3.6e12);
        hv_machine_jump_counter(&m, (uint64_t)part / 125 * 3);
        clock_behind_ns -= part;
        link = 3;
        jumped = 1;
    }
    if (clock_behind_ns) {
        int next = link;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, CLOCK_STEP_MS * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            clock_fix_step(run, next);
        });
    }
    if (!clock_behind_ns && clock_link_down) clock_set_link(1);
    pthread_mutex_unlock(&clock_mu);
    if (jumped) { /* as after a start: macOS now takes the user as idle for that long */
        usleep(200000);
        hv_vm_mouse_move(1, 0);
        hv_vm_mouse_move(-1, 0);
    }
}

static void clock_fix_start(void) {
    pthread_mutex_lock(&clock_mu);
    if (clock_behind_ns) {
        uint64_t run = ++clock_run;
        clock_from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        hv_guest_clock_serve(60);
        fprintf(stderr, "hengevm: clock: away %.1f h: the Mac's counter goes on where it stopped, its date follows\n", (double)clock_behind_ns / 3.6e12);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, CLOCK_DOWN_MS * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            clock_fix_step(run, 0);
        });
    }
    pthread_mutex_unlock(&clock_mu);
}

/* A pause or the end of the machine: no step runs after this. The cable is back in, and what the Mac's date still lacks
   is for the next resume (paused_wall_ns). Device lock not held. */
static int64_t clock_fix_cancel(void) {
    pthread_mutex_lock(&clock_mu);
    clock_run++;
    int64_t behind = clock_behind_ns, off = behind ? clock_error_ns() : INT64_MIN;
    if (off != INT64_MIN && llabs(off) < CLOCK_NEAR_S * (int64_t)NSEC_PER_SEC) behind = 0; /* set since the last step */
    clock_behind_ns = 0;
    if (clock_link_down) clock_set_link(1);
    pthread_mutex_unlock(&clock_mu);
    return behind;
}

int hv_vm_pause(void) {
    pthread_mutex_lock(&pause_mu);
    while (atomic_load(&sleeping) == WAKING && pause_state == 2)
        pthread_cond_wait(&pause_cv, &pause_mu);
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

int hv_vm_sleeping(void) { return atomic_load(&sleeping) == ASLEEP; }

/* Any user input wakes a sleeping Mac: the input functions below call this before their input_stopping check. */
int hv_vm_wake_input(void) {
    if (!atomic_load(&sleeping)) return 0;
    pthread_mutex_lock(&pause_mu);
    if (atomic_load(&sleeping) == ASLEEP && atomic_load(&wake_allowed)) {
        atomic_store(&wake_requested, 1);
        pthread_cond_broadcast(&pause_cv);
    }
    pthread_mutex_unlock(&pause_mu);
    return 1; /* device queues belong to the snapshot until the wake */
}

int hv_vm_paused(void) {
    pthread_mutex_lock(&pause_mu);
    int r = pause_state == 2;
    pthread_mutex_unlock(&pause_mu);
    return r;
}

void hv_vm_prepare_wake(uint64_t entry, uint64_t counter, int64_t wall_ns, int user_wake) {
    if (entry && atomic_load(&sleeping) == AWAKE) pending_wake = "sleep recovery";
    /* A restore already populated the working set. Touching every hole
       would force gigabytes of zeroes into the backing file as well. */
    prefault_pending = 0;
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
    pthread_mutex_lock(&clock_mu);
    clock_run++;
    clock_behind_ns = 0;
    if (!entry && resume_at - counter >= CLOCK_STEADY_S * 24000000ull && !resume_clock_is("jump") && net_on &&
        hv_virtio_net_hears_link(board.net)) { /* a guest's own sleep keeps its own time: macOS reads the RTC */
        clock_behind_ns = (int64_t)((resume_at - counter) / 3 * 125);
        resume_at = counter;
    }
    pthread_mutex_unlock(&clock_mu);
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
    uint64_t wake_entry = was_sleeping ? cpus[0].sleep_entry : 0;
    int user_wake = atomic_exchange(&wake_requested, 0);
    int r = -1;
    if (hv_virtio_blk_start(board.root_blk) || hv_virtio_blk_start(board.aux_blk) || hv_virtio_fs_start(board.fs)) {
        fprintf(stderr, "hengevm: resume: cannot restart storage workers\n");
    } else {
        hv_vm_prepare_wake(wake_entry, paused_counter, paused_wall_ns, user_wake);
        if (sound_on) hv_audio_attach(board.snd);
        r = hv_vm_start(cpu0_ours, exit_cb, consume_save);
        if (r && sound_on) hv_audio_detach();
    }
    if (!r && was_sleeping) sleep_finish(1);
    if (r && (!was_sleeping || !consume_save) && !atomic_load(&host_stop)) {
        /* No CPU passed the start gate. Roll back the workers that did
           start, so the only copy of the Mac stays available for retry. */
        hv_virtio_blk_stop(board.root_blk);
        hv_virtio_blk_stop(board.aux_blk);
        hv_virtio_fs_stop(board.fs);
        for (int i = 0; i < ncpus; i++) atomic_store(&cpus[i].halted, HV_HALT_SAVE);
        if (was_sleeping) {
            cpus[0].sleep_entry = wake_entry;
            atomic_store(&cpus[0].halted, HV_HALT_SLEEP);
            atomic_store(&sleep_save_status, -1);
            atomic_store(&sleeping, ASLEEP);
        }
        set_pause_state(2);
    }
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
    if (hv_vm_flush_disks()) r = HV_VM_EXIT_DISK;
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
    atomic_store(&sleeping, AWAKE);
    if (atomic_load(&host_stop)) goto failed;
    if (consume_save && unlink(consume_save) != 0) {
        perror("hengevm: cannot retire the saved Mac");
        failure = -2;
        goto failed;
    }
    /* A prepared or cancelled restore must never play the saved audio.
       Start the output alongside the CPUs, after the save is retired. */
    hv_virtio_snd_resume(board.snd);
    if (prefault_pending) {
        hv_vmapple_prefault(&board);
        prefault_pending = 0;
    }
    if (dt_fixup_pending) {
        hv_dt_fixup_run();
        dt_fixup_pending = 0;
    }
    pause_state = 0;
    if (pending_wake) {
        atomic_store(&last_wake, pending_wake);
        pending_wake = NULL;
    }
    atomic_store(&input_stopping, 0);
    start_ok = 1;
    clock_fix_start();
    pthread_cond_broadcast(&pause_cv);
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
    if (atomic_load(&sleeping)) notify_sleep_monitor();
    else hv_machine_halt(&m, HV_HALT_HOST);
}

/* Guest sleep can start without the UI bridge taking its VM lock. Close
   admission and wait out any direct producer before freezing device state.
   The pointer queue is drained separately, outside this short write lock. */
static int begin_input(int wake) {
    pthread_rwlock_rdlock(&input_lock);
    /* A key-up or lift from resigning active only clears host bookkeeping.
       Its down report was already neutralized as the guest went to sleep. */
    if (!(wake ? hv_vm_wake_input() : atomic_load(&sleeping)) && !atomic_load(&input_stopping)) return 1;
    pthread_rwlock_unlock(&input_lock);
    return 0;
}

static void end_input(void) { pthread_rwlock_unlock(&input_lock); }

static void linux_key(uint16_t code, int down) {
    if (!code || code > 255) return;
    const HvInputEvent report[] = {{HV_EV_KEY, code, !!down}, {HV_EV_SYN, 0, 0}};
    hv_virtio_input_send_events(board.keyboard, report, 2);
}

void hv_vm_power_button(int ms) {
    if (!begin_input(1)) return;
    if (board.linux_guest) {
        linux_key(116, 1); /* KEY_POWER, handled by systemd-logind */
        usleep((useconds_t)ms * 1000);
        linux_key(116, 0);
        end_input();
        return;
    }
    if (!board.gpio) { end_input(); return; }
    char how[160];
    hv_pl061_describe(board.gpio, how, sizeof how);
    fprintf(stderr, "hengevm: the power button, pressed for %d ms (the Mac's GPIO: %s)\n", ms, how);
    hv_pl061_set_input(board.gpio, HV_PL061_POWER_PIN, 1);
    hv_machine_wake(&m);
    usleep((useconds_t)ms * 1000);
    hv_pl061_set_input(board.gpio, HV_PL061_POWER_PIN, 0);
    hv_machine_wake(&m);
    end_input();
}

/* macOS's virtio mouse driver drops BTN_RIGHT, so the right button is a Control-click, with the right
   Control. The USB keyboard and virtio mouse travel over separate buses. The waits run on a serial queue that the pointer's
   moves and buttons all go through, so they stay in order and the caller (often the main thread) never
   waits. The guest's right Control and left button each have two owners, and stay down while either holds them. */
#define HID_RIGHT_CONTROL 0xe4
#define LINUX_KEY_RIGHTCTRL 97
static os_unfair_lock rctrl_lock = OS_UNFAIR_LOCK_INIT;
static int rctrl_user, rctrl_click;
static int left_user, left_click, left_sent, middle_sent; /* only the pointer queue touches these */
static uint64_t linux_last_point;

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

static void mouse_action(uint16_t type, uint16_t code, int value);

static void stop_input(int release) {
    pthread_rwlock_wrlock(&input_lock);
    atomic_store(&input_stopping, 1);
    pthread_rwlock_unlock(&input_lock);
    dispatch_sync(pointer_queue(), ^{
        if (release) {
            if (left_sent) mouse_action(HV_EV_KEY, HV_BTN_LEFT, 0);
            if (middle_sent) mouse_action(HV_EV_KEY, HV_BTN_MIDDLE, 0);
            hv_xhci_release_all(board.usb);
        }
        left_user = left_click = left_sent = middle_sent = 0;
        linux_last_point = 0;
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
    if (!begin_input(down)) return;
    hv_qos_input(&m);
    if (board.linux_guest) linux_key(code, down);
    else if (code == LINUX_KEY_RIGHTCTRL) rctrl_hold(&rctrl_user, down);
    else hv_xhci_key_linux(board.usb, code, down);
    end_input();
}

void hv_vm_key_hid(uint8_t usage, int down) {
    if (!begin_input(down)) return;
    hv_qos_input(&m);
    if (board.linux_guest) {
        if (usage >= 0xe0) { /* Only modifiers can depend on the Linux panel. */
            hv_dev_lock(&m);
            usage = hv_arch_link_hid(board.arch_link, usage, down);
            hv_dev_unlock(&m);
        }
        linux_key(hv_linux_key_from_hid(usage), down);
    } else if (usage == HID_RIGHT_CONTROL) rctrl_hold(&rctrl_user, down);
    else hv_xhci_key(board.usb, usage, down);
    end_input();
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
    if (!begin_input(1)) return;
    hv_qos_pointer(&m);
    wake_display();
    int64_t packed = (int64_t)((uint64_t)(uint32_t)dx << 32 | (uint32_t)dy);
    dispatch_async_f(pointer_queue(), (void *)(intptr_t)packed, move_now);
    end_input();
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

/* Two unconditional 50 ms delays expired the next two wheel steps even
   when both drivers took their reports at once. Give the keyboard a USB
   poll and the mouse a processing interval, then check once. If a driver
   is behind, keep the full grace period. No polling loop or stale replay. */
static void click_wait(int keyboard) {
    useconds_t minimum = keyboard ? 12000 : 8500;
    usleep(minimum);
    if (atomic_load(&input_stopping)) return;
    int drained = 0;
    if (keyboard && board.usb) {
        pthread_mutex_lock(&board.usb->mu);
        drained = board.usb->rhead == board.usb->rtail;
        pthread_mutex_unlock(&board.usb->mu);
    } else if (!keyboard && board.mouse) {
        pthread_mutex_lock(&board.mouse->mu);
        drained = board.mouse->head == board.mouse->tail;
        pthread_mutex_unlock(&board.mouse->mu);
    }
    if (!drained) usleep(50000 - minimum);
}

static void button_now(void *ctx) {
    if (atomic_load(&input_stopping)) return;
    intptr_t v = (intptr_t)ctx;
    int button = (int)(v >> 1), down = (int)(v & 1);
    if (button == 0) {
        left_user = down;
        left_update();
    } else if (button == 1 && board.linux_guest) {
        mouse_action(HV_EV_KEY, HV_BTN_RIGHT, down);
    } else if (button == 1 && down != left_click) {
        if (down) {
            rctrl_hold(&rctrl_click, 1);
            click_wait(1);
            if (atomic_load(&input_stopping)) return;
        }
        left_click = down;
        left_update();
        if (!down) {
            click_wait(0);
            rctrl_hold(&rctrl_click, 0);
            usleep(7000); /* let the release reach the keyboard before a following wheel step */
        }
    } else if (button == 2) {
        middle_sent = down;
        mouse_action(HV_EV_KEY, HV_BTN_MIDDLE, down);
    }
}

void hv_vm_mouse_button(int button, int down) {
    if (button < 0 || button > 2 || !begin_input(down)) return;
    hv_qos_input(&m);
    wake_display();
    dispatch_async_f(pointer_queue(), (void *)(intptr_t)(button << 1 | !!down), button_now);
    end_input();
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
    if (!begin_input(1)) return;
    hv_qos_input(&m);
    wake_display();
    int64_t packed = (int64_t)((uint64_t)(uint32_t)amount << 32 | axis);
    dispatch_async_f(pointer_queue(), (void *)(intptr_t)packed, wheel_now);
    end_input();
}
void hv_vm_mouse_wheel(int dy) { wheel_async(HV_REL_WHEEL, dy); }
void hv_vm_mouse_hwheel(int dx) { wheel_async(HV_REL_HWHEEL, dx); }

void hv_vm_scroll_step(int dx, int dy) {
    if (!begin_input(1)) return;
    HvWheelTicket ticket = hv_scroll_trace_wheel();
    hv_qos_input(&m);
    wake_display();
    /* The pointer queue orders wheel steps with clicks. Discard steps
       older than one wheel interval, including during a slow click. */
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    dispatch_async(pointer_queue(), ^{
        HvWheelState state = atomic_load(&input_stopping) ? HV_WHEEL_STOPPED :
            clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - now >= NSEC_PER_SEC / 24 ? HV_WHEEL_EXPIRED : HV_WHEEL_DISPATCHED;
        hv_scroll_trace_dispatch(ticket, state);
        if (state == HV_WHEEL_DISPATCHED) hv_virtio_input_scroll_traced(board.mouse, dx, dy, ticket);
    });
    end_input();
}

void hv_vm_touch(int id, int phase, int x, int y, uint32_t ts_ms) {
    if (!begin_input(phase != 2)) return;
    hv_qos_input(&m);
    wake_display();
    if (x < 0) x = 0;
    if (x > HV_TP_SENSOR_X) x = HV_TP_SENSOR_X;
    if (y < 0) y = 0;
    if (y > HV_TP_SENSOR_Y) y = HV_TP_SENSOR_Y;
    hv_xhci_touch(board.usb, id, phase, x, y, ts_ms);
    end_input();
}

void hv_vm_touch_frame(uint32_t ts_ms) {
    if (!begin_input(0)) return;
    hv_xhci_touch_frame(board.usb, ts_ms);
    end_input();
}

void hv_vm_scroll_pair(int id, int phase, int left, int right, int y, uint32_t ts_ms) {
    if (!begin_input(phase != 2)) return;
    if (phase != 2) hv_scroll_trace_input(); /* 2: the fingers lift */
    hv_qos_input(&m);
    wake_display();
    hv_xhci_scroll_pair(board.usb, id, phase, left, right, y, ts_ms);
    end_input();
}

void hv_vm_touch_button(int down) {
    if (!begin_input(down)) return;
    hv_qos_input(&m);
    wake_display();
    hv_xhci_touch_button(board.usb, down);
    end_input();
}

/* libinput maps [0,max+1) onto the full output. */
static uint32_t linux_axis(double value) {
    if (value <= 0) return 0;
    if (value >= 1) return HV_ABS_MAX;
    return (uint32_t)(value * (HV_ABS_MAX + 1));
}

static void linux_point(void *ctx) {
    if (atomic_load(&input_stopping)) return;
    uint64_t packed = (uint64_t)(uintptr_t)ctx;
    uint32_t x = packed >> 32, y = (uint32_t)packed;
    /* Linux filters unchanged axes even after relative movement or a
       resize. On a repeat, change X by one unit and restore the exact
       value in the same report. libinput sees a single final position. */
    unsigned skip = packed != linux_last_point;
    linux_last_point = packed;
    const HvInputEvent report[] = {
        {HV_EV_ABS, HV_ABS_X, x ^ 1},
        {HV_EV_ABS, HV_ABS_X, x}, {HV_EV_ABS, HV_ABS_Y, y}, {HV_EV_SYN, 0, 0}
    };
    hv_virtio_input_send_events(board.mouse, report + skip, 4 - skip);
}

void hv_vm_pointer_at(double x, double y) {
    if (!isfinite(x) || !isfinite(y) || !begin_input(1)) return;
    hv_qos_pointer(&m);
    wake_display();
    if (board.linux_guest) {
        uint64_t packed = (uint64_t)linux_axis(x) << 32 | linux_axis(y);
        dispatch_async_f(pointer_queue(), (void *)(uintptr_t)packed, linux_point);
    } else {
        hv_xhci_pointer(board.usb, (int)(x * HV_PTR_MAX + 0.5), (int)(y * HV_PTR_MAX + 0.5));
    }
    end_input();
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
