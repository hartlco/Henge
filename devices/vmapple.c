#include "vmapple.h"
#include "pvg_lite.h"
#include "sysreg.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <mach/mach_time.h>
#include <mach/vm_map.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>
#include <TargetConditionals.h>

#include "timer.h"

#define ROM_SIZE 0x00100000ull

/* pvpanic (MMIO): reads give the events supported, as QEMU's default
   (panicked, crash loaded); a write reports one. */
static uint64_t pvpanic_read(void *opaque, uint64_t off, unsigned size) {
    (void)opaque, (void)off, (void)size;
    return 3;
}

static void pvpanic_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    (void)off, (void)size;
    HvVmapple *b = opaque;
    b->panic_events = v;
    fprintf(stderr, "hengevm: guest reported a panic (pvpanic event %llx)\n", (unsigned long long)v);
    /* The panic text, wherever the kernel formatted it (pram is not always
       where the log ends up, e.g. in the restore OS). */
    const char key[] = "panic(cpu ";
    for (uint8_t *p = b->ram, *end = b->ram + b->ram_size; p && p < end;) {
        p = memmem(p, (size_t)(end - p), key, sizeof key - 1);
        if (!p) break;
        size_t n = 0;
        while (p + n < end && n < 3000 && (p[n] == '\n' || p[n] == '\t' || (p[n] >= 32 && p[n] < 127))) n++;
        if (n > 80) {
            /* The log goes on past NULs (backtrace, kexts): print what reads as text. */
            char out[6001];
            size_t k = 0;
            for (size_t i = 0; i < 6000 && p + i < end && k < 6000; i++) {
                uint8_t c = p[i];
                if (c == '\n' || c == '\t' || (c >= 32 && c < 127)) out[k++] = (char)c;
                else if (c == 0 && k && out[k - 1] != '\n') out[k++] = '\n';
            }
            out[k] = 0;
            fprintf(stderr, "hengevm: panic text at PA %llx:\n%s\n", (unsigned long long)(VMAPPLE_MEM + (uint64_t)(p - b->ram)), out);
            break;
        }
        p += sizeof key - 1;
    }
    if (v & 1) hv_machine_halt(b->m, HV_HALT_PANIC);
}

/* Not in QEMU's vmapple, which targets macOS 12 guests. iBootStage2 (Sequoia)
   reads 0x30240040 and uses its PL031 driver ("pl031-rtc") if the value is
   0xf001, or an Apple virtual RTC ("avp-rtc") otherwise. HengeVM has a PL031,
   so it answers 0xf001. The kernel's AppleVirtualPlatformRTC uses the same
   window: +0 is a 64-bit microsecond counter, and wall time is the counter
   plus an offset the driver keeps in NVRAM ("AvpRtc", absent until the guest
   sets the clock), so the counter is Unix time in microseconds. +0x18 bit 0
   enables it, +0x20 is the interrupt control and +0x38 the alarm; they are
   plain storage here (the driver arms no alarm). Anything else is logged. */
static uint64_t rtc_select_read(void *opaque, uint64_t off, unsigned size) {
    HvVmapple *b = opaque;
    if (off == 0x40) return 0xf001;
    if (off < 0x40 && !(off & 7) && off) return b->avp_rtc[off / 8];
    if (off == 0 || off == 4) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t us = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000;
        return off ? us >> 32 : size == 4 ? (uint32_t)us : us;
    }
    if (b->m->log) fprintf(stderr, "hengevm: read of unknown register 0x%llx+%llx (size %u)\n",
                           (unsigned long long)VMAPPLE_RTC_SELECT, (unsigned long long)off, size);
    return 0;
}

static void rtc_select_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvVmapple *b = opaque;
    if (off && off < 0x40 && !(off & 7)) {
        b->avp_rtc[off / 8] = v;
        return;
    }
    if (b->m->log) fprintf(stderr, "hengevm: write of unknown register 0x%llx+%llx = %llx (size %u)\n",
                           (unsigned long long)VMAPPLE_RTC_SELECT, (unsigned long long)off, (unsigned long long)v, size);
}

/* macOS 27's virtual Mac (device tree: avp-ctrr at arm-io +0x20260000, avp-sealed-registers at +0x20270000).
   iBEC (mBoot-20457) reads an information block from avp-ctrr before it locks the kernel's text, and panics
   (4962211b03d706d:203) on a machine without one:
     +0x00 magic 'ctrr' (0x63747272)   +0x04 version 1   +0x0c must be > 7   +0x10 must be < 15
     +0x20, +0x28 the physical range the locked regions must lie in   +0x50, +0x70 must be 7
   then programs region registers (+0x40.., +0xc0.., +0xd0). Nothing is enforced here: both devices are
   plain registers that keep what is written, which is all the firmware can see of them. HV_AVP_LOG logs them. */
typedef struct {
    const char *name;
    int log;
    uint8_t regs[0x10000];
} AvpRegs;

static uint64_t avp_regs_read(void *opaque, uint64_t off, unsigned size) {
    AvpRegs *r = opaque;
    uint64_t v = 0;
    if (off + size <= sizeof r->regs) memcpy(&v, r->regs + off, size);
    if (r->log) fprintf(stderr, "hengevm: %s read +%llx (size %u) = %llx\n", r->name, (unsigned long long)off, size,
                        (unsigned long long)v);
    return v;
}

static void avp_regs_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    AvpRegs *r = opaque;
    if (off + size <= sizeof r->regs) memcpy(r->regs + off, &v, size);
    if (r->log) fprintf(stderr, "hengevm: %s write +%llx (size %u) = %llx\n", r->name, (unsigned long long)off, size,
                        (unsigned long long)v);
}

static void avp_put(AvpRegs *r, uint64_t off, uint64_t v, unsigned size) { memcpy(r->regs + off, &v, size); }

static void avp_regs_create(HvVmapple *b, uint64_t ram_size) {
    HvMachine *m = b->m;
    AvpRegs *ctrr = calloc(1, sizeof *ctrr), *sealed = calloc(1, sizeof *sealed);
    b->ctrr = ctrr, b->sealed = sealed;
    ctrr->name = "avp-ctrr", sealed->name = "avp-sealed-registers";
    ctrr->log = sealed->log = getenv("HV_AVP_LOG") != NULL;
    avp_put(ctrr, 0x00, 0x63747272, 4);
    avp_put(ctrr, 0x04, 1, 4);
    avp_put(ctrr, 0x0c, 14, 4);
    avp_put(ctrr, 0x10, 14, 4);
    avp_put(ctrr, 0x20, VMAPPLE_MEM, 8);
    avp_put(ctrr, 0x28, VMAPPLE_MEM + ram_size, 8);
    avp_put(ctrr, 0x50, 7, 8);
    avp_put(ctrr, 0x70, 7, 8);
    hv_machine_add_mmio(m, VMAPPLE_CTRR, sizeof ctrr->regs, ctrr, avp_regs_read, avp_regs_write, "avp-ctrr");
    hv_machine_add_mmio(m, VMAPPLE_SEALED, sizeof sealed->regs, sealed, avp_regs_read, avp_regs_write, "avp-sealed-registers");
}

/* The guest's device tree gives the GIC a third region (gic,vmapple1), and
   the kernel's AppleVirtualPlatformPCIEMSIController asserts that the type
   register at +0x8 has bit 31 ("valid") set. It splits the rest into two
   13-bit fields and uses +0x40 as the doorbell: an MSI frame in the style of
   GICv2m, so it follows that layout: base INTID in bits 28..16, count in bits
   12..0, and a write of an INTID to +0x40 makes it pending. */
static uint64_t gic_msi_read(void *opaque, uint64_t off, unsigned size) {
    HvVmapple *b = opaque;
    if (off == 0x8) return 1u << 31 | (uint32_t)VMAPPLE_MSI_BASE << 16 | VMAPPLE_MSI_COUNT;
    if (b->m->log) fprintf(stderr, "hengevm: gic msi frame read +%llx (size %u)\n", (unsigned long long)off, size);
    return 0;
}

static void gic_msi_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvVmapple *b = opaque;
    if (off == 0x40) {
        if (v >= VMAPPLE_MSI_BASE && v < VMAPPLE_MSI_BASE + VMAPPLE_MSI_COUNT) hv_gicv3_pend(b->gic, (int)v);
        else if (b->m->log) fprintf(stderr, "hengevm: msi doorbell for INTID %llu outside the frame\n", (unsigned long long)v);
        return;
    }
    if (b->m->log) fprintf(stderr, "hengevm: gic msi frame write +%llx = %llx (size %u)\n", (unsigned long long)off,
                           (unsigned long long)v, size);
}

/* Guest RAM the memory limit does not count: asking the kernel to leave these
   pages out of this process's footprint. It allows that once a debugger has
   been attached, which is how an iOS app gets to use JIT at all. Returns NULL
   if it is refused. In pieces, as one memory entry has a size limit. */
extern kern_return_t mach_memory_entry_ownership(mach_port_t entry, task_t owner, int ledger_tag, int ledger_flags);

static uint8_t *alloc_no_footprint(uint64_t size) {
    enum { CHUNK = 128u << 20, MAP_MEM_LEDGER_TAGGED_ = 0x002000, MAP_MEM_NAMED_CREATE_ = 0x020000, LEDGER_TAG_DEFAULT = 1, LEDGER_NO_FOOTPRINT = 1 };
    vm_address_t base = 0;
    if (vm_allocate(mach_task_self(), &base, size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) return NULL;
    for (uint64_t off = 0; off < size; off += CHUNK) {
        uint64_t len = size - off < CHUNK ? size - off : CHUNK;
        memory_object_size_t got = len;
        mach_port_t entry = MACH_PORT_NULL;
        kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &got, 0, MAP_MEM_NAMED_CREATE_ | MAP_MEM_LEDGER_TAGGED_ | VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL);
        if (kr == KERN_SUCCESS) kr = mach_memory_entry_ownership(entry, TASK_NULL, LEDGER_TAG_DEFAULT, LEDGER_NO_FOOTPRINT);
        if (kr == KERN_SUCCESS) {
            vm_address_t to = base + off;
            kr = vm_map(mach_task_self(), &to, len, 0, VM_FLAGS_OVERWRITE, entry, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
        }
        if (entry != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), entry);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "hengevm: guest RAM outside the footprint refused: %s\n", mach_error_string(kr));
            vm_deallocate(mach_task_self(), base, size);
            return NULL;
        }
    }
    fprintf(stderr, "hengevm: guest RAM (%llu MB) is outside the footprint\n", (unsigned long long)(size >> 20));
    return (uint8_t *)base;
}

/* An Apple register block's bytes (64 KB), for saving the machine. */
uint8_t *hv_vmapple_avp_regs(void *avp) { return avp ? ((AvpRegs *)avp)->regs : NULL; }

/* A mapped file's page is slow to touch the first time. During a cold boot
   get there before the guest does. Adding zero does not change its data. */
static void *prefault_thread(void *arg) {
    HvVmapple *b = arg;
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (uint64_t off = 0; off < b->ram_size; off += 0x4000) {
        if (!__atomic_load_n(&b->prefault_started, __ATOMIC_RELAXED)) return NULL;
        __atomic_fetch_add((volatile uint64_t *)(b->ram + off), 0, __ATOMIC_RELAXED);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    fprintf(stderr, "hengevm: guest RAM file ready in %.1f s\n", (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9);
    return NULL;
}

void hv_vmapple_prefault(HvVmapple *b) {
    if (b->ram_fd < 0 || getenv("HV_RAM_NO_PREFAULT")) return;
    if (__atomic_exchange_n(&b->prefault_started, 1, __ATOMIC_RELAXED)) return;
    if (pthread_create(&b->prefault_thread, NULL, prefault_thread, b) != 0)
        __atomic_store_n(&b->prefault_started, 0, __ATOMIC_RELAXED);
}

void hv_vmapple_stop_prefault(HvVmapple *b) {
    if (__atomic_exchange_n(&b->prefault_started, 0, __ATOMIC_RELAXED)) pthread_join(b->prefault_thread, NULL);
}

static uint64_t tick_locked(HvMachine *m, HvCpu *cpu) {
    HvVmapple *b = m->tick_opaque;
    uint64_t deadline = hv_timer_update(b->gic, cpu);
    if (cpu->index != 0) return deadline; /* the others only have their own timers to look after */
    hv_pl031_tick(b->rtc);
    if (b->poll) b->poll();
    hv_pvg_lite_poll(b->pvg);
    hv_virtio_blk_poll(b->root_blk);
    hv_virtio_blk_poll(b->aux_blk);
    hv_xhci_poll(b->usb);
    hv_virtio_input_poll(b->keyboard);
    hv_virtio_input_poll(b->mouse);
    hv_virtio_snd_poll(b->snd);
    if (b->linux_guest && b->snd && b->snd->running) {
        /* Bound audio latency even during a route change or when the
           wall clock is draining the queue without a render callback. */
        uint64_t audio = mach_absolute_time() + 240000;
        if (!deadline || deadline > audio) deadline = audio;
    }
    hv_virtio_usb_poll(b->vusb);
    hv_virtio_balloon_poll(b->balloon);
    hv_virtio_vt_poll(b->vt);
    hv_virtio_fs_poll(b->fs);
    hv_virtio_power_poll(b->power);
    hv_bdif_poll(b->bdif);
    return deadline; /* every GIC state change already updated the CPU's lines */
}

/* Devices and the GIC are shared by the CPUs: one at a time. */
static uint64_t tick(HvMachine *m, HvCpu *cpu) {
    if (cpu->index != 0) return hv_timer_update(((HvVmapple *)m->tick_opaque)->gic, cpu); /* its own timer: the GIC's lock only */
    hv_dev_lock(m);
    uint64_t deadline = tick_locked(m, cpu);
    hv_dev_unlock(m);
    return deadline;
}

static uint64_t timer_tick(HvMachine *m, HvCpu *cpu) {
    return hv_timer_update(((HvVmapple *)m->tick_opaque)->gic, cpu);
}

static void linux_resize_irq(void *context, int level) {
    hv_gicv3_set_irq(context, 32 + HV_LINUX_DISPLAY_SPI, level);
}

int hv_vmapple_create(HvVmapple *b, HvMachine *m, HvCpu *cpu, uint64_t ram_size, HvDisk *root, HvDisk *aux,
                      const HvCfgParams *cfg, const uint8_t mac[6]) {
    memset(b, 0, sizeof *b);
    b->ram_fd = -1;
    b->m = m;
    b->cpu = cpu;
    if (cfg->linux_guest && ((ram_size & 0xfffff) || !hv_linux_resources_valid(ram_size >> 20, cfg->nr_cpus)))
        return -1;
    b->ncpus = cfg->nr_cpus ? (int)cfg->nr_cpus : 1;
    if (b->ncpus > HV_MAX_CPUS) b->ncpus = HV_MAX_CPUS;
    b->ram_size = ram_size;
    /* HV_RAM_FILE: guest RAM in a file. iOS's memory limit counts anonymous
       pages and not pages of a mapped file, which it can also write out and
       drop by itself, so the guest can have more RAM than the app may hold.
       The file is unlinked at once and goes away with the process. */
    const char *ram_file = getenv("HV_RAM_FILE");
    b->ram = MAP_FAILED;
    if (!getenv("HV_RAM_NO_LEDGER")) {
        uint8_t *free_of_footprint = alloc_no_footprint(ram_size);
        if (free_of_footprint) b->ram = free_of_footprint;
    }
    if (b->ram == MAP_FAILED && ram_file && *ram_file) {
        int fd = open(ram_file, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            unlink(ram_file);
            if (ftruncate(fd, (off_t)ram_size) == 0)
                b->ram = mmap(NULL, ram_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (b->ram != MAP_FAILED) b->ram_fd = fd; /* the balloon punches holes in it */
            else close(fd);
        }
        if (b->ram == MAP_FAILED) fprintf(stderr, "hengevm: guest RAM file %s failed: %s; using anonymous memory\n", ram_file, strerror(errno));
        else {
            fprintf(stderr, "hengevm: guest RAM (%llu MB) is backed by a file\n", (unsigned long long)(ram_size >> 20));
        }
    }
    if (b->ram == MAP_FAILED) b->ram = mmap(NULL, ram_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (b->ram == MAP_FAILED) return -1;
    b->linux_guest = cfg->linux_guest;
    if (!b->linux_guest) {
        b->rom = mmap(NULL, ROM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (b->rom == MAP_FAILED) return -1;
        /* QEMU maps the firmware as RAM, and so do we. */
        hv_machine_add_ram(m, VMAPPLE_FIRMWARE, ROM_SIZE, b->rom, 0);
    }
    uint64_t low = b->linux_guest ? HV_LINUX_LOW_SIZE : ram_size;
    if (hv_machine_add_ram(m, VMAPPLE_MEM, low, b->ram, 0)) return -1;
    /* Keep a single host allocation and the same offsets for all of the
       original devices. Only the guest physical address space has a gap. */
    _Static_assert(VMAPPLE_MEM + HV_LINUX_LOW_SIZE <= HVK_BASE, "low RAM overlaps Vulkan");
    _Static_assert(HVK_BASE + HVK_CONTROL_SIZE + HVK_MEMORY_SIZE <= HV_LINUX_HIGH_MEM, "high RAM overlaps Vulkan");
    if (ram_size > low && hv_machine_add_ram(m, HV_LINUX_HIGH_MEM, ram_size - low, b->ram + low, 0))
        return -1;

    b->gic = hv_gicv3_create(m, VMAPPLE_GIC_DIST, VMAPPLE_GIC_REDIST);
    b->uart = hv_pl011_create(m, b->gic, VMAPPLE_UART, 32 + VMAPPLE_IRQ_UART);
    b->rtc = hv_pl031_create(m, b->gic, VMAPPLE_RTC, 32 + VMAPPLE_IRQ_RTC);
    m->tick = tick;
    m->timer_tick = timer_tick;
    m->tick_opaque = b;
    cpu->m = m;
    if (b->linux_guest) {
        /* Tickless Linux. Input, disk, networking, Shared and UIO all
           wake a parked CPU directly. Keep a slow fallback for the RTC. */
        m->idle_poll_ms = 250;
        b->wayland = hv_wayland_create(b->ram + HV_LINUX_UPLOAD_OFFSET);
        hv_wayland_set_resize_irq(b->wayland, linux_resize_irq, b->gic);
        if (hv_machine_add_mmio(m, VMAPPLE_GFX, 0x4000, b->wayland, hv_wayland_read, hv_wayland_write,
                                "wayland-metal") != 0) return -1;
        b->arch_video = hv_arch_video_create(b->ram + HV_LINUX_VIDEO_OFFSET);
        if (hv_machine_add_mmio(m, VMAPPLE_IOSFC, 0x4000, b->arch_video, hv_arch_video_read, hv_arch_video_write,
                                "arch-video") != 0) return -1;
        /* A hardware codec may take a few milliseconds. Its own lock
           allows the other CPU to service input and storage meanwhile. */
        m->mmio[m->nmmio - 1].self_locked = 1;
        b->arch_link = hv_arch_link_create(b->gic, 32 + HV_LINUX_HELPER_SPI, b->ram + HV_LINUX_HELPER_OFFSET);
        if (!b->arch_link || hv_machine_add_mmio(m, HV_LINUX_HELPER_MMIO, 0x4000, b->arch_link,
                hv_arch_link_read, hv_arch_link_write, "arch-helper") != 0) return -1;
#ifdef HENGE_VULKAN
        /* Separate lazy RAM for the Vulkan command stream and buffers.
           Preserve all of Linux's regular RAM and the older DT layout. */
        b->arch_vulkan = hv_arch_vulkan_create(b->wayland);
        if (b->arch_vulkan && hv_machine_add_ram(m, HVK_BASE, HVK_CONTROL_SIZE + HVK_MEMORY_SIZE,
                hv_arch_vulkan_shared(b->arch_vulkan), 0)) return -1;
        /* A guest probing a disabled device must be able to read a zero ID. */
        if (hv_machine_add_mmio(m, HVK_MMIO, 0x4000, b->arch_vulkan,
                hv_arch_vulkan_read, hv_arch_vulkan_write, "arch-vulkan")) return -1;
        m->mmio[m->nmmio - 1].self_locked = 1;
#endif
        /* Keep slot numbers in sync with the device tree's INTx map. */
        b->pcie = hv_pcie_create(m, b->gic, VMAPPLE_PCIE_ECAM, 0x100000, VMAPPLE_PCIE_MMIO, 0x10000000,
                                 32 + VMAPPLE_IRQ_PCIE);
        b->root_blk = hv_virtio_blk_create(m, b->pcie, root, HV_VBLK_PLAIN);
        b->net = hv_virtio_net_create(m, b->pcie, mac, 0); /* no MSI doorbell on this board */
        b->keyboard = hv_virtio_input_create(m, b->pcie, HV_VINPUT_KEYBOARD);
        b->mouse = hv_virtio_input_create(m, b->pcie, HV_VINPUT_LINUX_MOUSE);
        if (cfg->linux_share) {
            b->fs = hv_virtio_fs_create(m, b->pcie, cfg->linux_share, "Henge", 1);
            if (!b->fs) return -1;
        }
        if (!cfg->omit_sound_device && !getenv("HV_NO_SOUND")) b->snd = hv_virtio_snd_create(m, b->pcie);
        if (b->snd) b->snd->alsa_delay = 1;
        return b->root_blk && b->net && b->keyboard && b->mouse ? 0 : -1;
    }
    hv_machine_add_mmio(m, VMAPPLE_GIC_MSI, 0x10000, b, gic_msi_read, gic_msi_write, "gic-msi");
    b->gpio = hv_pl061_create(m, b->gic, VMAPPLE_GPIO, 32 + VMAPPLE_IRQ_GPIO);
    b->bdif = hv_bdif_create(m, VMAPPLE_BDOOR, root, aux);
    b->aes = hv_aes_create(m, b->gic, VMAPPLE_AES_1, VMAPPLE_AES_2, 32 + VMAPPLE_IRQ_AES);
    hv_machine_add_mmio(m, VMAPPLE_PVPANIC, 2, b, pvpanic_read, pvpanic_write, "pvpanic");
    b->pvg = hv_pvg_lite_create(m, b->gic, VMAPPLE_GFX, VMAPPLE_IOSFC, 32 + 0x11, 32 + 0x10);
    hv_machine_add_mmio(m, VMAPPLE_RTC_SELECT, 0x4000, b, rtc_select_read, rtc_select_write, "rtc-select");
    avp_regs_create(b, ram_size);
    HvCfgParams p = *cfg;
    p.ram_size = ram_size;
    b->cfg = hv_cfg_create(m, VMAPPLE_CONFIG, &p);
    b->pcie = hv_pcie_create(m, b->gic, VMAPPLE_PCIE_ECAM, 0x10000000, VMAPPLE_PCIE_MMIO, 0x1fff0000,
                             32 + VMAPPLE_IRQ_PCIE);
    /* Same order as QEMU's documented command line: aux, root, then the NIC. */
    if (aux) b->aux_blk = hv_virtio_blk_create(m, b->pcie, aux, HV_VBLK_AUX);
    if (root) b->root_blk = hv_virtio_blk_create(m, b->pcie, root, HV_VBLK_ROOT);
    if (mac) b->net = hv_virtio_net_create(m, b->pcie, mac, 1);
    b->usb = getenv("HV_NO_XHCI") ? NULL : hv_xhci_create(m, b->pcie);
    /* HV_INPUT_ORDER (experiment): "keyboard" = keyboard only, "swap" = mouse first. */
    const char *order = getenv("HV_INPUT_ORDER");
    if (order && !strcmp(order, "swap")) b->mouse = hv_virtio_input_create(m, b->pcie, HV_VINPUT_MOUSE);
    b->keyboard = hv_virtio_input_create(m, b->pcie, HV_VINPUT_KEYBOARD);
    if (!order) b->mouse = hv_virtio_input_create(m, b->pcie, HV_VINPUT_MOUSE);
    if (!cfg->omit_sound_device && !getenv("HV_NO_SOUND")) b->snd = hv_virtio_snd_create(m, b->pcie);
    if ((aux && !b->aux_blk) || (root && !b->root_blk)) return -1;
    /* The memory balloon, for testing only: HV_BALLOON=MB asks the Mac for that much from the start (macOS
       hands memory over but never takes it back before it restarts). */
    if (getenv("HV_BALLOON")) {
        b->balloon = hv_virtio_balloon_create(m, b->pcie, b->ram, VMAPPLE_MEM, ram_size, b->ram_fd);
        hv_virtio_balloon_set_target(b->balloon, (uint64_t)atoll(getenv("HV_BALLOON")) << 20);
    }
    /* Hardware video decoding on the host's VideoToolbox, as Apple's virtual Macs have it (no device if the host has
       no such session or cannot put an IOSurface over guest RAM). HV_VT=0 leaves it out. */
    if (!getenv("HV_VT") || atoi(getenv("HV_VT"))) b->vt = hv_virtio_vt_create(m, b->pcie, b->pvg);
    /* The shared folder as a file system macOS mounts by itself (virtio-fs), next to the network share. HV_FS=0 leaves
       it out; HV_FS_TAG names it otherwise (then mount_virtiofs mounts it by that name). */
    if (hv_virtio_fs_folder() && !(getenv("HV_FS") && !atoi(getenv("HV_FS"))))
        b->fs = hv_virtio_fs_create(m, b->pcie, hv_virtio_fs_folder(), getenv("HV_FS_TAG") ? getenv("HV_FS_TAG") : HV_VFS_TAG, 0);
    /* The host's battery as the Mac's own (Apple's virtual battery, devices/virtio_power.c): on an iPad always, on a
       Mac only with HV_BATTERY or HV_BATTERY_FILE (lab). HV_POWER=0 leaves it out. */
    int battery = hv_power_from_env();
#if TARGET_OS_IPHONE
    battery = 1;
#endif
    if (battery && !(getenv("HV_POWER") && !atoi(getenv("HV_POWER")))) b->power = hv_virtio_power_create(m, b->pcie);
    /* Installer boots (the ROM goes to DFU) get the USB device port, as VZ gives it. */
    if (cfg->run_installer1 || cfg->run_installer2) {
        b->vusb = hv_virtio_usb_create(m, b->pcie);
        b->bdif->usb = b->vusb;
    }

    return 0;
}

int hv_vmapple_load_rom(HvVmapple *b, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(b->rom, 1, ROM_SIZE, f);
    int more = fgetc(f) != EOF;
    fclose(f);
    return n == 0 || more ? -1 : 0;
}

void hv_vmapple_reset_cpu(HvVmapple *b) {
    b->m->cntvoff = hv_counter();
    for (int i = 0; i < b->ncpus; i++) {
        HvCpu *c = &b->cpu[i];
        hv_cpu_reset_index(c, b->m, (uint32_t)i);
        c->mpidr = 0x80000000u | (uint32_t)i; /* Aff0 = the config's cpu_ids[i], bit 31 RES1 */
        c->pc = VMAPPLE_FIRMWARE;
        c->off = i != 0; /* secondaries wait for PSCI CPU_ON */
    }
}

/* Linux's arm64 boot protocol. The uncompressed Image is little endian, the
   flattened device tree is big endian. The optional display initramfs and
   its matching tree come from the app bundle. */
int hv_vmapple_boot_linux(HvVmapple *b, const char *image, const char *dtb, const char *initrd) {
    const size_t tree = 64u << 20, limit = 2u << 20;
    if (!b->linux_guest) return -1;
    FILE *f = fopen(image, "rb");
    if (!f) return -1;
    uint8_t header[64];
    size_t n = fread(header, 1, sizeof header, f);
    uint64_t offset, size;
    if (n != sizeof header || memcmp(header + 56, "ARM\x64", 4)) { fclose(f); return -1; }
    memcpy(&offset, header + 8, 8);
    memcpy(&size, header + 16, 8);
    if (offset >= tree || (offset & 3) || size < sizeof header || size > tree - offset || (header[24] & 1)) {
        fclose(f);
        return -1;
    }
    memcpy(b->ram + offset, header, sizeof header);
    n = fread(b->ram + offset + sizeof header, 1, size - sizeof header, f);
    int invalid = !n || fgetc(f) != EOF || ferror(f);
    fclose(f);
    if (invalid) return -1;
    f = fopen(dtb, "rb");
    if (!f) return -1;
    uint8_t *blob = b->ram + tree;
    n = fread(blob, 1, limit, f);
    invalid = n < 40 || fgetc(f) != EOF || ferror(f);
    fclose(f);
    uint32_t length;
    memcpy(&length, blob + 4, 4);
    if (invalid || memcmp(blob, "\xd0\x0d\xfe\xed", 4) || __builtin_bswap32(length) != n) return -1;
    static const char placeholder[32] = "Henge-rng-seed-v1";
    void *seed = memmem(blob, n, placeholder, sizeof placeholder);
    if (!seed) return -1;
    arc4random_buf(seed, sizeof placeholder);
    if ((b->ram_size != HV_LINUX_LOW_SIZE || b->ncpus != HV_LINUX_CPUS) &&
        hv_arch_configure_fdt(blob, n, limit, b->ram_size, b->ncpus)) return HV_LINUX_INCOMPATIBLE_TREE;
    if (initrd) {
        /* linux,initrd-start = 0x76000000, separate from Image and DTB.
           The build script sets initrd-end to the exact compressed size. */
        const size_t start = 96u << 20;
        f = fopen(initrd, "rb");
        if (!f) return -1;
        size_t bytes = fread(b->ram + start, 1, 8u << 20, f);
        invalid = bytes < 10 || fgetc(f) != EOF || ferror(f);
        fclose(f);
        if (invalid || b->ram[start] != 0x1f || b->ram[start + 1] != 0x8b) return -1;
    }
    hv_vmapple_reset_cpu(b);
    b->cpu[0].pc = VMAPPLE_MEM + offset;
    b->cpu[0].x[0] = VMAPPLE_MEM + tree;
    return 0;
}

void hv_vmapple_destroy(HvVmapple *b) {
    hv_vmapple_stop_prefault(b);
    /* Device workers and GPU completions can still touch RAM and the GIC. */
    hv_virtio_blk_destroy(b->root_blk);
    hv_virtio_blk_destroy(b->aux_blk);
    hv_virtio_vt_destroy(b->vt);
    hv_virtio_fs_destroy(b->fs);
    hv_pvg_lite_destroy(b->pvg);
    hv_arch_video_destroy(b->arch_video);
    hv_arch_link_destroy(b->arch_link);
#ifdef HENGE_VULKAN
    hv_arch_vulkan_destroy(b->arch_vulkan);
#endif
    hv_wayland_destroy(b->wayland);
    if (b->vusb) {
        hv_vusb_set_online(b->vusb, 0);
        pthread_mutex_destroy(&b->vusb->mu);
        pthread_cond_destroy(&b->vusb->cv);
        free(b->vusb);
    }
    if (b->snd) { free(b->snd->ring); free(b->snd); }
    free(b->balloon);
    free(b->power);
    if (b->keyboard) { pthread_mutex_destroy(&b->keyboard->mu); free(b->keyboard); }
    if (b->mouse) { pthread_mutex_destroy(&b->mouse->mu); free(b->mouse); }
    if (b->usb) { pthread_mutex_destroy(&b->usb->mu); free(b->usb); }
    if (b->gic) { pthread_mutex_destroy(&b->gic->mu); free(b->gic); }
    free(b->net);
    free(b->pcie);
    free(b->uart);
    free(b->rtc);
    free(b->gpio);
    free(b->bdif);
    free(b->aes);
    free(b->ctrr);
    free(b->sealed);
    free(b->cfg);
    if (b->rom && b->rom != MAP_FAILED) munmap(b->rom, ROM_SIZE);
    if (b->ram && b->ram != MAP_FAILED) munmap(b->ram, b->ram_size);
    if (b->ram_fd >= 0) close(b->ram_fd);
    memset(b, 0, sizeof *b);
    b->ram_fd = -1;
}
