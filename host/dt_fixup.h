#ifndef HENGEVM_DT_FIXUP_H
#define HENGEVM_DT_FIXUP_H

#include <stdint.h>

#include "platform.h"

/* The guest's device tree hardcodes two identity strings the config region
   cannot reach: /product/product-name ("Apple Virtual Machine 1", the About
   This Mac title and System Information's Model Name) and the root `model`
   ("VirtualMac2,1", hw.model and the Model Identifier). iBoot verifies the
   tree's signature once when it loads it, then fixes it up in place (serial,
   MACs, memory: the firmware's placeholders are sized for exactly that) and
   hands the same buffer to the kernel. While iBoot runs, this rewrites those
   two strings in guest RAM the same way. Nothing on disk changes.

   The window is iBoot's run: once the kernel has copied the tree into the
   IORegistry, editing the blob no longer reaches userspace. Two ways in: a
   magic scan of guest RAM early on, and — precise — the exact tree boot_args
   names (hv_dt_fixup_tree), re-patched every tick until the GPU draws, which
   catches a tree iBoot only finalises at the handoff.

   HV_SIP=0xNN with HV_SIP_DT=1 (lab, off without both) additionally writes
   /chosen/asmb "lp-sip0", the SIP configuration XNU's csr_bootstrap reads
   before anything else (see dt_fixup.c for the room the packed ADT leaves for
   it). Nothing of the tree's SIP part is touched without both settings; the
   app uses the live variable in vm.c.

   HV_BOOTARGS="...": appends the string to boot_args.CommandLine, the command
   line XNU's arm_init copies out of iBoot's structure (the path PE_parse_boot_argn
   reads). Lab only, off by default: it exists to test whether AMFI's page-in
   signature checks can be skipped (docs/amfi-off.md: on Sequoia's 24G90 kernel,
   amfi_get_out_of_my_way=1 does not skip them). */

/* Copies the strings (NULL or empty: leave that one alone). Returns 1 if there
   is anything to do. ram is the guest's RAM (ram_base its physical base, for
   reading boot_args pointers), which the scan reads and writes. */
int hv_dt_fixup_start(uint8_t *ram, uint64_t ram_size, uint64_t ram_base, const char *product_name, const char *model_id);
/* Reuse the scanner's boot_args location for the boot display. The caller
   validates the current video fields before use. UINT64_MAX if unknown. */
uint64_t hv_dt_fixup_boot_offset(void);
/* 1: ram is anonymous memory, whose pages the host never handed out are zero (mincore): the scan leaves them alone
   rather than make them real memory. 0 (default): it reads all of it. Before hv_dt_fixup_start. */
void hv_dt_fixup_untouched_zero(int on);
/* The rest of the machine's identity (devices/platform.c), written into the tree's own properties
   when the firmware's tree has them: serial-number, mlb-serial-number and model-number as strings,
   system-id as sixteen bytes, and with a model the board-side names (target-type, compatible...).
   NULL (the default, and every Mac that has not chosen an identity) leaves all of that alone, so the
   walks below do exactly what they did before. The installer keeps the stock identity. Call before
   hv_dt_fixup_start; it applies to that start only, so a later machine does not inherit it. Ported
   from upstream's Mac identity work (the iDream port). */
void hv_dt_fixup_set_identity(const HvPlatformId *id);
/* Start the background scan thread (does not stall the guest's CPU). */
void hv_dt_fixup_run(void);
/* Quiesce before saving RAM. Returns nonzero if the in-memory Mac
   should resume the watch when its CPU threads restart. */
int hv_dt_fixup_pause(void);
/* One synchronous pass (tests; the thread calls this too). */
void hv_dt_fixup_poll(void);
/* The exact tree boot_args names, as a RAM offset and length: the final blob
   iBoot hands the kernel. Re-patched every poll until hv_dt_fixup_stop.
   Returns 1 if it took the address (a valid tree is there). */
int hv_dt_fixup_tree(uint64_t offset, uint64_t len);
/* The guest's GPU has drawn: the kernel has the tree in its registry now.
   Logs what became of the rewrite. Does not wait for the scan thread (it runs on a guest CPU thread). */
void hv_dt_fixup_stop(void);
/* The Mac went to sleep: its kernel took the tree long ago. Ends the scan like hv_dt_fixup_stop, with its own log line,
   so the 1 ms re-patch doesn't run on through the sleep. */
void hv_dt_fixup_stop_asleep(void);
/* Stops the scan and waits for its thread to end. Before the guest's RAM is freed: the thread reads and writes it,
   and a Mac stopped before its GPU drew (or within the vmm-present wait) still has it running. hv_dt_fixup_start
   calls it too, so a new machine never shares state with an old scan. Safe to call any number of times. */
void hv_dt_fixup_join(void);
/* Clears /defaults/vmm-present (kern.hv_vmm_present) in the held boot tree now, if HV_HIDE_VMM allows it (on by
   default). The scan thread calls this on its own once the guest has booted; tests call it directly. */
void hv_dt_fixup_clear_vmm(void);
/* HV_SIP lab: log the held tree's /chosen/asmb properties, the lp-sip0 slot's raw bytes, and where boot_args
   points now (the input file's "sipdump"). */
void hv_dt_fixup_sip_dump(void);
/* The guest's CPU 0 has switched to the kernel's vectors (vm.c notices this each tick): iBoot has handed over and
   boot_args exists. The boot-args write makes its 1 ms search fast only from the handoff on — 768 MB a pass is too
   much to spin through iBoot's whole run, and too late to start after the kernel has the structure. */
void hv_dt_fixup_kernel_up(void);
/* Called right after that, on the CPU thread: the tree iBoot has just handed over is patched before the kernel's
   startup can read it, instead of waiting for the scan thread's next poll. */
void hv_dt_fixup_handoff(void);
/* Rewrites one blob in place; returns how many strings changed. (Also tests.) */
int hv_dt_fixup_blob(uint8_t *blob, uint64_t avail);
/* A checked FDT header, read once. hv_dt_fixup_blob = hv_dtb_header, then hv_dt_fixup_walk with that snapshot: the
   guest runs while the host walks its tree, and a header it changes mid-walk cannot move the walk's bounds. */
typedef struct {
    uint32_t total, off_struct, off_strings, size_struct, size_strings;
} HvDtbHeader;
int hv_dtb_header(const uint8_t *blob, uint64_t avail, HvDtbHeader *h);
int hv_dt_fixup_walk(uint8_t *blob, const HvDtbHeader *h);

#endif
