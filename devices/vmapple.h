#ifndef HENGEVM_VMAPPLE_H
#define HENGEVM_VMAPPLE_H

#include <stdint.h>

#include "aes.h"
#include "bdif.h"
#include "cfg.h"
#include "gicv3.h"
#include "pcie.h"
#include "pl011.h"
#include "pl061.h"
#include "pl031.h"
#include "virtio_blk.h"
#include "virtio_input.h"
#include "virtio_usb.h"
#include "xhci.h"
#include "virtio_net.h"
#include "virtio_snd.h"
#include "virtio_balloon.h"
#include "virtio_power.h"
#include "virtio_vt.h"
#include "virtio_fs.h"
#include "wayland_metal.h"
#include "arch_video.h"
#include "arch_link.h"
#include "arch_vulkan.h"

/* The virtual Mac: QEMU's vmapple memory map and interrupt numbers (hw/vmapple/vmapple.c). */
#define VMAPPLE_FIRMWARE   0x00100000ull /* 1 MB: the boot ROM */
#define VMAPPLE_CONFIG     0x00400000ull
#define VMAPPLE_GIC_DIST   0x10000000ull
#define VMAPPLE_GIC_REDIST 0x10010000ull
#define VMAPPLE_GIC_MSI    0x1fff0000ull /* third gic reg in the guest's device tree; not in QEMU */
#define VMAPPLE_UART       0x20010000ull
#define VMAPPLE_RTC        0x20050000ull
#define VMAPPLE_GPIO       0x20060000ull
#define VMAPPLE_PVPANIC    0x20070000ull
#define VMAPPLE_BDOOR      0x30000000ull
#define VMAPPLE_GFX        0x30200000ull /* paravirtualized graphics */
#define VMAPPLE_IOSFC      0x30210000ull
#define VMAPPLE_AES_1      0x30220000ull
#define VMAPPLE_AES_2      0x30230000ull
#define VMAPPLE_RTC_SELECT 0x30240000ull /* not in QEMU's map; see vmapple.c */
#define VMAPPLE_CTRR       0x30260000ull /* macOS 27: avp-ctrr, the kernel text lock's information and registers */
#define VMAPPLE_SEALED     0x30270000ull /* macOS 27: avp-sealed-registers */
#define VMAPPLE_PCIE_ECAM  0x40000000ull
#define VMAPPLE_PCIE_MMIO  0x50000000ull
#define VMAPPLE_MEM        0x70000000ull

/* The released Arch kernels support four CPUs. Keep the original 2 GiB
   bank (including the display and helper pages) at its published address.
   Extra RAM starts above the Vulkan device, even when it is disabled. */
#define HV_LINUX_RAM_MB 2048
#define HV_LINUX_CPUS 2
#define HV_LINUX_LOW_SIZE ((uint64_t)HV_LINUX_RAM_MB << 20)
#define HV_LINUX_MAX_RAM_MB 16384
#define HV_LINUX_MAX_CPUS 4
#define HV_LINUX_HIGH_MEM UINT64_C(0x120000000)
static inline int hv_linux_resources_valid(uint64_t ram_mb, int cpus) {
    return ram_mb >= HV_LINUX_RAM_MB && ram_mb <= HV_LINUX_MAX_RAM_MB && !(ram_mb % 1024) &&
           cpus >= 1 && cpus <= HV_LINUX_MAX_CPUS;
}

#define HV_LINUX_FB_OFFSET 0x7f800000ull
#define HV_LINUX_UPLOAD_OFFSET 0x7f000000ull
#define HV_LINUX_VIDEO_OFFSET 0x7e000000ull
#define HV_LINUX_HELPER_OFFSET 0x7de00000ull
#define HV_LINUX_HELPER_MMIO 0x30220000ull
#define HV_LINUX_HELPER_SPI 5
#define HV_LINUX_DISPLAY_SPI 6
#define HV_LINUX_WIDTH 1280
#define HV_LINUX_HEIGHT 864

/* SPI numbers; the INTID is 32 more. */
#define VMAPPLE_IRQ_UART 1
#define VMAPPLE_IRQ_RTC 2
#define VMAPPLE_IRQ_GPIO 5
#define VMAPPLE_IRQ_AES 0x12
#define VMAPPLE_IRQ_PCIE 0x20
#define VMAPPLE_MSI_BASE 96   /* INTIDs handed out through the MSI frame */
#define VMAPPLE_MSI_COUNT 64

typedef struct HvVmapple {
    uint64_t avp_rtc[8];     /* Apple virtual RTC control registers +0x00..+0x38 (only +0x18, +0x20, +0x38 are written) */
    HvMachine *m;
    HvCpu *cpu;
    int ncpus;
    HvGic *gic;
    HvPl011 *uart;
    HvPl031 *rtc;
    HvPl061 *gpio;
    HvPcie *pcie;
    HvBdif *bdif;
    HvAes *aes;
    struct HvPvgLite *pvg;   /* our own graphics device (the Mac replaces it with the framework) */
    HvVirtioBlk *aux_blk, *root_blk;
    HvVirtioNet *net;
    HvVirtioSnd *snd;
    HvVirtioBalloon *balloon; /* HV_BALLOON=MB (the first target; 0 = none yet) adds it; off by default until tried on a phone */
    HvVirtioInput *keyboard, *mouse;
    HvXhci *usb;             /* USB controller with the keyboard macOS actually uses */
    HvVirtioUsb *vusb;       /* the USB device port an installer talks to (installer boots only) */
    HvVirtioVt *vt;          /* hardware video decoding on the host's VideoToolbox (HV_VT=1) */
    HvVirtioFs *fs;          /* the shared folder as a file system (virtio-fs), when there is one */
    HvVirtioPower *power;    /* the host's battery as the Mac's own (Apple's virtual battery) */
    uint8_t *cfg, *rom, *ram;
    uint64_t ram_size;
    int ram_fd;              /* the file under guest RAM, kept open for the balloon's holes, or -1 */
    uint64_t panic_events;   /* last pvpanic event the guest reported */
    void *ctrr, *sealed;
    pthread_t prefault_thread;
    int prefault_started;
    void (*poll)(void);      /* extra device work on the CPU thread each tick (Mac PVG) */

    /* Arch-only tail, excluded from the Mac Pause file layout. Keep
       additions to the Mac above this boundary (host/snapshot.c). */
    int linux_guest;
    HvWayland *wayland;
    HvArchVideo *arch_video;
    HvArchLink *arch_link;
    HvArchVulkan *arch_vulkan;
} HvVmapple;

/* Builds the machine around m and cfg->nr_cpus CPUs (cpus is an array of them). Disks may be NULL (no device then).
   Guest RAM is reserved, not committed: pages are only used once touched. */
int hv_vmapple_create(HvVmapple *b, HvMachine *m, HvCpu *cpus, uint64_t ram_size, HvDisk *root, HvDisk *aux,
                      const HvCfgParams *cfg, const uint8_t mac[6]);
/* Copies a boot ROM image into the firmware region. */
int hv_vmapple_load_rom(HvVmapple *b, const char *path);
enum { HV_LINUX_INCOMPATIBLE_TREE = -2 };
int hv_vmapple_boot_linux(HvVmapple *b, const char *image, const char *dtb, const char *initrd);
/* Adjust only the in-memory copy, before entering the Linux kernel. */
int hv_arch_configure_fdt(uint8_t *blob, size_t length, size_t capacity, uint64_t ram_size, int cpus);
/* CPU reset: EL1, MMU off, interrupts masked, at the start of the ROM. */
void hv_vmapple_reset_cpu(HvVmapple *b);
/* No CPU or host device callback may be using the board. */
void hv_vmapple_destroy(HvVmapple *b);
/* Start only for a committed cold boot. Stop before a save or teardown. */
void hv_vmapple_prefault(HvVmapple *b);
void hv_vmapple_stop_prefault(HvVmapple *b);
uint8_t *hv_vmapple_avp_regs(void *avp);

#endif
