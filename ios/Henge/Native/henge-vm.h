/* The engine (HengeVM, ../host/vm.h) as the Swift side sees it. */
#ifndef HENGE_VM_H
#define HENGE_VM_H

#include <stddef.h>
#include <stdint.h>

/* Builds the machine from imported files, on the JIT region the app holds
   (henge_ios_jit_prewarm), and starts it. 0, or -1 with a reason in err. */
int henge_vm_boot(const char *rom, const char *disk, const char *aux, uint64_t ecid, uint64_t seed, uint64_t ram_mb,
                  int cpus, char *err, size_t errlen);
/* Load off the main thread. A successful preparation holds a private machine
   in state 3 with all CPUs stopped and any save intact. Its owner finishes
   exactly once, with run=1 in the foreground or run=0 to abandon the start.
   The synchronous progress callback may return nonzero to cancel a read. */
int henge_vm_prepare_start(const char *rom, const char *disk, const char *aux, uint64_t ecid, uint64_t seed, uint64_t ram_mb,
                           int cpus, const char *path, const char *ident, int (^progress)(uint64_t, uint64_t),
                           uint64_t *ticket, char *err, size_t errlen);
/* Uses the same exclusive session and finish_start gate as the Mac. */
int henge_vm_prepare_arch(const char *image, const char *dtb, const char *initrd, const char *disk, const char *shared,
                          uint64_t ram_mb, int cpus, int audio, uint64_t *ticket, char *err, size_t errlen);
void henge_vm_arch_status(const char *zone, int percent, int plugged, int thermal, int cpu);
/* Pass NULL to request the guest's text. Poll while the action is visible.
   0 pending, 1 complete (free any returned text), -2 empty, -3 too long,
   -1 unavailable. A later request always supersedes the earlier one. */
uint64_t henge_vm_arch_clipboard_begin(const char *text);
int henge_vm_arch_clipboard_result(uint64_t ticket, char **text);
void henge_vm_arch_clipboard_cancel(uint64_t ticket);
int henge_vm_finish_start(uint64_t ticket, int run, char *err, size_t errlen);
/* Installs macOS from an IPSW onto a new machine (blank disk and auxiliary
   storage): boots the ROM in DFU mode and runs the restore over its USB port,
   as Virtualization.framework's installer does. workdir is scratch space.
   0, or -1 with a reason in err; progress below. */
int henge_vm_install(const char *rom, const char *disk, const char *aux, uint64_t ecid, const char *ipsw,
                     const char *workdir, uint64_t ram_mb, int cpus, char *err, size_t errlen);
/* The restore's step (0 detect, 1 prepare, 2 system image, 3 verify, 4 firmware,
   6 FUD, 7 personalized images; 100 done, 101 failed) and how far it is (0..1). */
int henge_install_step(void);
double henge_install_progress(void);
/* Writes a blank auxiliary storage file (what VZMacAuxiliaryStorage makes). 0 or -1. */
int henge_make_aux(const char *path);

/* Instant resume (../host/snapshot.h). henge_vm_suspend stops a running Mac where it is and writes it to path; it
   stays paused (state 4) until henge_vm_continue runs it on, or henge_vm_stop ends it. 0 if saved; -1 with a
   reason if not (the Mac then still runs, unless it stopped by itself meanwhile). henge_vm_resume is henge_vm_boot
   from a saved Mac: the same settings, and the disk exactly as it was saved, or it fails and nothing runs.
   Resume and continue consume a save at the last step before guest execution. Failures keep the file. ident is
   what the file is valid for (the Mac and its settings; the engine adds its disk and its virtual hardware, so a later
   build with the same hardware resumes it). henge_vm_saved_ok: 0 if path is a whole saved Mac for ident, and its size
   and save time; -2 if it is for another ident, -3 if it needs other hardware, -1 if there is none whole. */
int henge_vm_suspend(const char *path, const char *ident, char *err, size_t errlen);
/* The two halves of henge_vm_suspend. Pausing needs the GPU (what only it holds goes back into the Mac's memory), which
   iOS refuses an app in the background: pause when Henge stops being active, save once it is in the background. */
int henge_vm_pause(char *err, size_t errlen);
int henge_vm_save(const char *path, const char *ident, char *err, size_t errlen);
/* 1 if withdrawn or superseded, 0 if saved, -1 if a save failed.
   The cancellation check must not wait on the VM or the UI thread. */
int henge_vm_save_automatic(const char *path, const char *ident, uint64_t generation, int (^cancelled)(void),
                            uint64_t *written, char *err, size_t errlen);
/* If it fails with state 4, RAM is the only copy. Retry or save before releasing it. */
int henge_vm_continue(void);
int henge_vm_resume(const char *rom, const char *disk, const char *aux, uint64_t ecid, uint64_t seed, uint64_t ram_mb,
                    int cpus, const char *path, const char *ident, char *err, size_t errlen);
int henge_vm_saved_ok(const char *path, const char *ident, uint64_t *bytes, int64_t *saved_at);
int henge_vm_saved_requirements(const char *path, uint64_t *ram_mb, int *cpus);

/* 0 not started, 1 running, 2 stopped, 3 starting/stopping, 4 paused (saved, or being saved).
   Normal guests are fully released before state 2; installer sessions retain
   their restore stack and can_start stays false. */
int henge_vm_state(void);
/* 1 while the guest itself is suspended (PSCI SYSTEM_SUSPEND). The monitor saves the stopped
   machine and wakes it on input or an RTC alarm. Check the save status before releasing Auto-Lock. */
int henge_vm_sleeping(void);
void henge_vm_allow_wake(int allowed);
const char *henge_vm_last_wake(void);
/* Configure automatic sleep recovery after a successful boot or resume. Independent of background Pause. */
void henge_vm_set_sleep_save(const char *path, const char *ident);
int henge_vm_sleep_save_status(void); /* 0 disabled/awake, 1 saving, 2 saved, -1 failed */
uint64_t henge_vm_press_serial(void); /* key, click or touch down */
uint64_t henge_vm_input_serial(void); /* advances on keys, pointer, touch and scroll input */
/* A new generation starts with each successful boot, even in the same view. */
uint64_t henge_vm_generation(void);
int henge_vm_can_start(void);
/* Human-readable terminal reason, once state is 2. */
const char *henge_vm_exit_reason(void);
/* Terminal outcome after state == 2. Generic HALT alone does not prove a
   guest shutdown (it also covers reset, host stop and guest panic). */
enum HengeVmOutcome {
    HENGE_VM_OUTCOME_ERROR, HENGE_VM_OUTCOME_SHUTDOWN, HENGE_VM_OUTCOME_RESTART,
    HENGE_VM_OUTCOME_HOST_STOP, HENGE_VM_OUTCOME_PANIC
};
int henge_vm_exit_outcome(void);
void henge_vm_stop(void);
/* The Mac's power button, pressed briefly: macOS asks whether to shut down, restart or sleep. Blocks 0.1 s. */
void henge_vm_power_button(void);
/* Testing: sets a translation knob (core/machine.h) in the running machine; nonzero if it exists. */
int henge_vm_knob(const char *name, int value);
/* The memory balloon (only with HV_BALLOON set before boot): asks the guest to hand over target_mb (when >= 0)
   and returns how many MB it has handed over, or -1 without a balloon. */
long henge_vm_balloon(long target_mb);

/* Progress, for the session screen. */
uint64_t henge_vm_blocks(void);            /* blocks the CPUs entered */
uint64_t henge_vm_net_frames(int sent);    /* Ethernet frames out (sent = 1) and in */
void henge_vm_net_bytes(uint64_t *sent, uint64_t *received); /* byte counts for the running Mac */
/* What went to and from the internet (not the Mac's own 10.0.2.x network) and the Wi-Fi wakes it took: an internet
   frame after 2 s without one. */
void henge_vm_net_internet(uint64_t *frames_out, uint64_t *frames_in, uint64_t *bytes_out, uint64_t *bytes_in, uint64_t *radio_wakes);
/* Sends the Mac left the checksum of to Henge, those of many TCP segments it passed on whole, and the receive
   buffers the Mac got frames in (several consecutive TCP segments can share one). */
void henge_vm_net_offload(uint64_t *checksummed, uint64_t *joined, uint64_t *receive_buffers);
void henge_vm_efficiency(uint64_t *slow_ms, uint64_t *input_ms, uint64_t *load_ms, uint64_t *pointer_ms, uint64_t *start_ms,
                         uint64_t *switches);
uint64_t henge_vm_dns(int which);          /* guest DNS queries answered through iOS's resolver (0), handed to libslirp (1), unanswered in time (2) */
int henge_vm_cpus_on(void);
/* Time the guest's CPUs have slept waiting for an interrupt, summed over them, in ns: 0 unless a Mac runs. Two
   readings and the CPU count give how busy the Mac was in between. A sleep counts once it ends. */
uint64_t henge_vm_idle_ns(void);                /* CPUs the guest has started */
int henge_vm_guest_el0(void);              /* any CPU running user code right now */

/* Input: Linux key codes, relative pointer, buttons 0 left 1 right 2 middle. */
/* The shared folder and clipboard (host/share.c). henge_vm_share goes before henge_vm_boot; agent and audio_tool may be NULL.
   henge_share_take_clipboard returns what the guest copied, once: a malloc'd string, or NULL. */
void henge_vm_share(const char *folder, const char *socket_path, const char *agent, const char *audio_tool);
void henge_share_set_clipboard(const char *text);
uint64_t henge_share_begin_paste(const char *text);
int henge_share_paste_status(uint64_t ticket);
void henge_share_end_paste(uint64_t ticket);
char *henge_share_take_clipboard(void);
long henge_share_agent_seen(void);
/* The menu bar helper (tools/henge-helper.m): its package and version for the Mac to download, when it was last heard
   from and its version, the status its menu shows (JSON), the clipboard as typed items (host/share.h), and what it asked
   for (HV_SHARE_PAUSE = 1). */
void henge_vm_share_helper(const char *path, const char *version);
/* Another folder of this device's (picked in Files: an SD card, a drive, another app's folder), shown to the Mac inside
   the shared folder as name. Any time, also while the Mac runs; the same name again replaces it. 0, or an errno. */
int henge_vm_share_folder(const char *name, const char *path);
void henge_vm_unshare_folder(const char *name);
long henge_share_helper_seen(char *version, size_t n);
int henge_share_guest_memory(uint32_t *swap_mb);
unsigned henge_vm_scroll_memory(uint32_t *wait_ms, uint32_t *swap_mb, uint32_t *decompressed_mb);
void henge_share_set_status(const char *json);
void henge_share_sleep_check(uint64_t ticket, int allow_sleep);
void henge_share_cancel_sleep(void);
int henge_share_sleep_answer(void); /* host/share.h: waiting, clear, system, display, unknown */
unsigned henge_share_take_requests(void);
void henge_share_set_clipboard_items(const void *items, size_t n);
void *henge_share_take_clipboard_items(size_t *n);
int henge_vm_cpu_class(void); /* 0 fast, 1 efficiency cores, 2 pointer class, -1 off */
/* This iPad's battery, for the Mac to show as its own (devices/virtio_power.c). Any time, also before a Mac starts:
   percent 0-100; plugged: on external power. */
void henge_vm_set_battery(double percent, int plugged, int charging, int full);

/* The size macOS is told its screen is. Before henge_vm_boot. */
void henge_vm_set_display(uint32_t width, uint32_t height);
void henge_vm_display_size(uint32_t *width, uint32_t *height);
/* Attach the virtual sound card on the next boot or resume. Enabled by default. */
void henge_vm_set_sound_device(int enabled);
/* What the guest's About This Mac says, for the next boot (NULL leaves the vmapple
   identity): the chip's name, the product name, and — experimental — the model
   identifier (hw.model). The chip goes through the config region; the other two
   are fixed up in the guest's device tree while iBoot runs (host/dt_fixup.c). */
void henge_vm_set_identity(const char *soc_name, const char *product_name, const char *model_id);
/* Apple Account compatibility for the next boot: 0 (the default) leaves the guest
   reporting itself as a virtual machine, which Apple's account services refuse. 1 is
   only reached after the person accepts AccountCompatibility's warning. */
void henge_vm_set_account_compat(int on);
/* The whole identity, for the next boot (VirtualMac.swift): chip, product name, model
   identifier, board id, serial, en0 MAC ("aa:bb:cc:dd:ee:ff") and board serial. NULL or empty
   leaves that part to the engine, which derives it from the ECID. */
void henge_vm_set_hardware_identity(const char *soc_name, const char *product_name, const char *model_id,
                                    const char *board_id, const char *serial, const char *mac_en0,
                                    const char *mlb);
/* The panel's physical size; 0, 0 for the default (a ~122 ppi, 1x screen). Before boot. */
void henge_vm_set_display_mm(uint32_t width_mm, uint32_t height_mm);
void henge_vm_key(uint16_t code, int down);
void henge_vm_key_hid(uint8_t usage, int down); /* a hardware keyboard: iOS gives each key's HID usage */
void henge_vm_mouse_move(int dx, int dy);
void henge_vm_mouse_button(int button, int down);
/* Wheel units: dy > 0 up, dx > 0 right. */
void henge_vm_mouse_scroll(int dx, int dy);
void henge_vm_scroll_step(int dx, int dy);
/* The Magic Trackpad 2 the Mac sees on its USB bus: a finger on it. phase: 0 down, 1 move, 2 up;
   finger a stable 1..15 per touch; x, y sensor units 0..8134, 0..5206. ts_ms is the touch
   sample's own clock in ms, so the guest computes finger speed from real sample timing. */
void henge_vm_touch(int finger, int phase, int x, int y, uint32_t ts_ms);
void henge_vm_touch_frame(uint32_t ts_ms); /* commit one frame with every finger that moved */
void henge_vm_scroll_pair(int id, int phase, int left, int right, int y, uint32_t ts_ms);

void henge_vm_touch_button(int down); /* the pad's full press (a click) */
/* Put the guest pointer at x, y, each 0..1 across its screen when iPadOS leaves the pointer unlocked. */
void henge_vm_pointer_at(double x, double y);
/* The Mac's relative mouse, for the log: events queued, delivered, dropped, still waiting, and event buffers the
   guest has posted. All zero when no Mac runs. */
void henge_vm_mouse_counts(uint64_t *queued, uint64_t *delivered, uint64_t *dropped, uint32_t *waiting, uint32_t *buffers);
/* Where the guest has its pointer, in display pixels. 0, or -1 before it has one. */
int henge_vm_pointer(int *x, int *y);
/* A small picture of the display, BGRA, width * height * 4 bytes. 0, or -1 before anything shows. */
int henge_vm_snapshot(uint8_t *bgra, int width, int height);

/* The boot framebuffer (Apple logo and progress bar), 32-bit BGRA, or -1 if
   the kernel has not got that far. A successful call returns an owned copy;
   release it with henge_vm_free_display after use. */
/// Where the Mac's GPU frames go: a CAMetalLayer. Keep it alive while the machine runs.
void henge_vm_set_display_layer(void *layer);
/* Linux's Metal compositor owns its own target. Layer changes never carry
   over to another virtual machine. */
void henge_vm_set_arch_layer(void *layer);
int henge_vm_arch_metal(void);
/* Wayland logical size and integer output scale (1 or 2). */
void henge_vm_arch_resize(uint32_t width, uint32_t height, uint32_t scale);
int henge_vm_arch_controls(int hidden);
/// How many frames have gone to it.
uint64_t henge_vm_gpu_frames(void);
/// Shows the newest frame once more, though the Mac drew nothing new.
void henge_vm_show_again(void);
/// Milliseconds from the GPU finishing a frame to the panel showing it (least, middle, most), of the frames timed since
/// the last call. Returns how many. Frames are timed only while the Mac fills the panel.
uint32_t henge_vm_shown(double *least, double *middle, double *most);
/* 1 while the Mac has its display off (it turns it off after some idle minutes, 2 on battery); any input from the
   iPad turns it on again. */
int henge_vm_display_off(void);
uint32_t henge_vm_display_hz(void);
int henge_vm_sound_running(void);
int henge_vm_shared_file_open(uint64_t device, uint64_t inode);
int henge_vm_boot_display(const uint8_t **pixels, int *width, int *height, int *stride);
/* Compare against the last Omarchy frame while the caller owns its pixels.
   0 returns a new copy, 1 means unchanged, -1 means no running display. */
int henge_vm_arch_frame(const uint8_t *previous, size_t bytes, const uint8_t **pixels, int *width, int *height, int *stride);
void henge_vm_free_display(const uint8_t *pixels);

/* The largest single mapping the address space takes right now, in MB (the
   increased virtual addressing entitlement raises it). */
uint64_t henge_largest_reservation_gb(void); /* measuring: the biggest PROT_NONE reservation, in GB */
uint64_t henge_largest_mapping_mb(void);
/* Bytes this process may still allocate before jetsam (os_proc_available_memory). */
size_t henge_available_memory(void);

#endif
