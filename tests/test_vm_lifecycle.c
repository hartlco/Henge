#include "henge-vm.h"
#include "henge-ios-jit.h"
#include "install.h"
#include "jit_region.h"
#include "pvg_lite.h"
#include "vm.h"
#include "../tools/arch/helper-wire.h"

#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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
/* Act like the panel. No real pasteboard is touched. */
static void check_arch_mouse(void) {
    HvVirtioInput *mouse = hv_vm_board()->mouse;
    check("Omarchy mouse present", mouse && mouse->kind == HV_VINPUT_LINUX_MOUSE);
    if (!mouse) return;
    HvVirtio *v = &mouse->vio;
    v->config_write(v, 0, 0x11 | (HV_EV_REL << 8), 2);
    check("Omarchy mouse keeps relative motion and both wheels",
          v->config[2] == 2 && v->config[8] == 0x43 && v->config[9] == 1);
    v->config_write(v, 0, 0x11 | (HV_EV_ABS << 8), 2);
    check("Omarchy mouse also advertises absolute X and Y", v->config[2] == 1 && v->config[8] == 3);
    for (unsigned i = 0; i < 3; i++) {
        const uint32_t axis[] = {0, HV_ABS_MAX, 0, 0, 0};
        v->config_write(v, 0, 0x12 | (i << 8), 2);
        check("Omarchy absolute axes have a bounded range", i == 2 ? !v->config[2] :
              v->config[2] == sizeof axis && !memcmp(v->config + 8, axis, sizeof axis));
    }

    // The test kernel loops without posting buffers. Read the ordered
    // reports a Linux driver would receive after a drag and lock change.
    henge_vm_pointer_at(NAN, 1);
    henge_vm_pointer_at(0, 0);
    henge_vm_mouse_button(0, 1);
    henge_vm_pointer_at(.5, .75);
    henge_vm_mouse_button(0, 0);
    henge_vm_mouse_move(-4, 7);
    henge_vm_pointer_at(.5, .75);
    henge_vm_mouse_scroll(-1, 1);
    henge_vm_pointer_at(2, -.25);
    const uint32_t x = (HV_ABS_MAX + 1) / 2, y = 3 * (HV_ABS_MAX + 1) / 4;
    const HvInputEvent syn = {HV_EV_SYN, 0, 0}, x0 = {HV_EV_REL, HV_REL_X, 0}, y0 = {HV_EV_REL, HV_REL_Y, 0};
    const HvInputEvent expected[] = {
        {HV_EV_ABS, HV_ABS_X, 1}, {HV_EV_ABS, HV_ABS_X, 0}, {HV_EV_ABS, HV_ABS_Y, 0}, syn,
        x0, y0, {HV_EV_KEY, HV_BTN_LEFT, 1}, syn,
        {HV_EV_ABS, HV_ABS_X, x}, {HV_EV_ABS, HV_ABS_Y, y}, syn,
        x0, y0, {HV_EV_KEY, HV_BTN_LEFT, 0}, syn,
        {HV_EV_REL, HV_REL_X, (uint32_t)-4}, {HV_EV_REL, HV_REL_Y, 7}, syn,
        {HV_EV_ABS, HV_ABS_X, x ^ 1}, {HV_EV_ABS, HV_ABS_X, x}, {HV_EV_ABS, HV_ABS_Y, y}, syn,
        x0, y0, {HV_EV_REL, HV_REL_WHEEL, 1}, syn,
        x0, y0, {HV_EV_REL, HV_REL_HWHEEL, (uint32_t)-1}, syn,
        {HV_EV_ABS, HV_ABS_X, HV_ABS_MAX}, {HV_EV_ABS, HV_ABS_Y, 0}, syn
    };
    size_t count = sizeof expected / sizeof expected[0];
    for (int i = 0; i < 2000; i++) {
        pthread_mutex_lock(&mouse->mu);
        int ready = mouse->queued >= count;
        pthread_mutex_unlock(&mouse->mu);
        if (ready) break;
        usleep(1000);
    }
    pthread_mutex_lock(&mouse->mu);
    check("Omarchy pointer positions, clicks, motion and scroll stay ordered",
          !mouse->head && mouse->tail == count && !mouse->dropped && !memcmp(mouse->ring, expected, sizeof expected));
    pthread_mutex_unlock(&mouse->mu);
}

static void check_arch_keyboard(HvArchLink *d) {
    HvVirtioInput *keyboard = hv_vm_board()->keyboard;
    check("Linux keyboard present", keyboard && keyboard->kind == HV_VINPUT_KEYBOARD);
    if (!keyboard) return;
    const unsigned reg = HH_ALT_SUPER * 4;
    hv_arch_link_write(d, reg, HH_SWAP_LEFT_ALT_SUPER, 2);
    hv_arch_link_write(d, reg, 42, 4);
    check("unsupported keyboard settings ignored", hv_arch_link_read(d, reg, 4) == HH_KEYS_NORMAL);
    henge_vm_key_hid(0xe2, 1); /* ordinary Option */
    henge_vm_key_hid(0xe2, 0);
    hv_arch_link_write(d, reg, HH_SWAP_LEFT_ALT_SUPER, 4);
    check("panel can enable the swap", hv_arch_link_read(d, reg, 4) == HH_SWAP_LEFT_ALT_SUPER);
    henge_vm_key_hid(0xe2, 1);
    henge_vm_key_hid(0x2c, 1); /* Option-Space */
    henge_vm_key_hid(0x2c, 0);
    henge_vm_key_hid(0x28, 1); /* Option-Enter without releasing Option */
    henge_vm_key_hid(0x28, 0);
    hv_arch_link_write(d, reg, HH_KEYS_NORMAL, 4);
    henge_vm_key_hid(0xe3, 1); /* both held across the change */
    henge_vm_key_hid(0xe2, 0);
    henge_vm_key_hid(0xe3, 0);
    henge_vm_key_hid(0xe3, 1); /* back to Super */
    henge_vm_key_hid(0xe3, 0);
    hv_arch_link_write(d, reg, HH_SWAP_LEFT_ALT_SUPER, 4);
    henge_vm_key_hid(0xe6, 1); /* AltGr */
    henge_vm_key_hid(0xe6, 0);
    henge_vm_key_hid(0xe7, 1); /* right Super */
    henge_vm_key_hid(0xe7, 0);
    henge_vm_key(56, 1); /* on-screen Alt and Super */
    henge_vm_key(56, 0);
    henge_vm_key(125, 1);
    henge_vm_key(125, 0);
    hv_arch_link_write(d, reg, HH_KEYS_NORMAL, 4);

    /* Positive codes are presses, negative codes are releases. */
    const int keys[] = {56, -56, 125, 57, -57, 28, -28, 56, -125, -56, 125, -125,
                        100, -100, 126, -126, 56, -56, 125, -125};
    pthread_mutex_lock(&keyboard->mu);
    check("one report per key transition", keyboard->tail == 2 * (sizeof keys / sizeof keys[0]));
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        HvInputEvent key = keyboard->ring[2 * i];
        check("Linux receives the expected modifier and matching release",
              key.type == HV_EV_KEY && key.code == abs(keys[i]) && key.value == (keys[i] > 0) &&
              keyboard->ring[2 * i + 1].type == HV_EV_SYN);
    }
    pthread_mutex_unlock(&keyboard->mu);
}

static void check_arch_link(void) {
    HvVmapple *b = hv_vm_board();
    HvArchLink *d = b->arch_link;
    struct hh_mailbox *mail = (struct hh_mailbox *)(b->ram + HV_LINUX_HELPER_OFFSET);
    check("no clipboard before panel is ready", !henge_vm_arch_clipboard_begin("test"));
    check("unsupported access width", hv_arch_link_read(d, HH_VERSION * 4, 8) == 0);
    hv_arch_link_write(d, HH_CONTROLS * 4, HH_HIDDEN, 4);
    check("no control requests before panel is ready", !henge_vm_arch_controls(0));
    hv_arch_link_write(d, HH_ALT_SUPER * 4, HH_SWAP_LEFT_ALT_SUPER, 4);
    check("keyboard stays standard before panel is ready", hv_arch_link_read(d, HH_ALT_SUPER * 4, 4) == HH_KEYS_NORMAL);
    hv_arch_link_write(d, HH_READY * 4, HH_MAGIC, 4);
    check_arch_keyboard(d);
    hv_arch_link_write(d, HH_CONTROLS * 4, HH_PANEL_READY, 4);
    check("panel auto-hide delivered once", henge_vm_arch_controls(0) == HH_PANEL_READY &&
          !henge_vm_arch_controls(1) && hv_arch_link_read(d, HH_CONTROLS * 4, 4) == HH_HIDDEN);
    hv_arch_link_write(d, HH_CONTROLS * 4, HH_SHOWN, 4);
    hv_arch_link_write(d, HH_CONTROLS * 4, HH_PANEL_READY, 4);
    check("explicit show takes priority", henge_vm_arch_controls(1) == HH_SHOWN && !henge_vm_arch_controls(0));
    hv_arch_link_write(d, HH_CONTROLS * 4, HH_HIDDEN, 4);
    check("panel can hide controls", henge_vm_arch_controls(0) == HH_HIDDEN);
    hv_arch_link_write(d, HH_CONTROLS * 4, 42, 4);
    check("unknown control request ignored", !henge_vm_arch_controls(1));
    hv_arch_link_write(d, HH_READY * 4, 0, 4);
    check("a panel disconnect restores controls", henge_vm_arch_controls(1) == HH_SHOWN);
    hv_arch_link_write(d, HH_READY * 4, HH_MAGIC, 4);
    henge_vm_arch_resize(1032, 1376, 2); /* also safe if Metal is unavailable */
    henge_vm_arch_status("Europe/Berlin", 73, 1, 2, 136);
    check("host status includes CPU, heat and battery",
          hv_arch_link_read(d, HH_STATUS * 4, 4) == (73 | HH_CHARGING | (2 << HH_THERMAL_SHIFT) | (136 << HH_CPU_SHIFT)) &&
          !strcmp(mail->timezone, "Europe/Berlin"));
    const char message[] = "line one\nGrüße\n";
    char *text = NULL;
    uint64_t send = henge_vm_arch_clipboard_begin(message);
    check("panel can read the specified text", send && mail->bytes == sizeof message - 1 &&
          !memcmp(message, mail->text, mail->bytes) && hv_arch_link_read(d, HH_OPERATION * 4, 4) == HH_SEND);
    hv_arch_link_write(d, HH_ACK * 4, (uint32_t)send, 4);
    mail->result = HH_OK;
    hv_arch_link_write(d, HH_DONE * 4, (uint32_t)send, 4);
    check("sending never returns a pasteboard write", henge_vm_arch_clipboard_result(send, &text) == 1 &&
          !text && !mail->text[0]);
    uint64_t first = henge_vm_arch_clipboard_begin(NULL);
    uint64_t next = henge_vm_arch_clipboard_begin(NULL);
    hv_arch_link_write(d, HH_DONE * 4, (uint32_t)first, 4);
    henge_vm_arch_clipboard_cancel(first);
    check("ignore stale completion and cancellation", first && next && first != next &&
          henge_vm_arch_clipboard_result(first, &text) < 0 && !henge_vm_arch_clipboard_result(next, &text));
    memcpy(mail->text, message, sizeof message);
    mail->bytes = sizeof message - 1;
    mail->result = HH_OK;
    hv_arch_link_write(d, HH_DONE * 4, (uint32_t)next, 4);
    memset(mail->text, 'x', sizeof message);
    check("receive an immutable reply once", henge_vm_arch_clipboard_result(next, &text) == 1 &&
          text && !strcmp(text, message));
    free(text);
    check("completed request cannot be reused", henge_vm_arch_clipboard_result(next, &text) < 0 && !text);
    uint64_t invalid = henge_vm_arch_clipboard_begin(NULL);
    mail->result = HH_OK;
    mail->bytes = HH_TEXT_MAX + 1;
    hv_arch_link_write(d, HH_DONE * 4, (uint32_t)invalid, 4);
    check("reject oversized clipboard response", henge_vm_arch_clipboard_result(invalid, &text) < 0 && !text);
    uint64_t cancelled = henge_vm_arch_clipboard_begin("cancel");
    henge_vm_arch_clipboard_cancel(cancelled);
    check("cancel discards outstanding text", !mail->bytes && !mail->text[0] &&
          henge_vm_arch_clipboard_result(cancelled, &text) < 0);
}

/* A minimal flattened tree, so changing the CPU topology and both RAM banks
   can be tested without an Omarchy download or a device tree compiler. */
static size_t arch_tree(uint8_t *blob, int cpus, uint64_t ram) {
    uint32_t *words = (uint32_t *)blob;
    size_t i = 14; /* header and empty reservation list */
    memset(blob, 0, 1024);
#define CELL(x) (words[i++] = __builtin_bswap32((uint32_t)(x)))
#define NODE(s) do { CELL(1); strcpy((char *)&words[i], (s)); i += (strlen(s) + 4) / 4; } while (0)
    NODE("");
    CELL(3); CELL(32); CELL(4); /* rng-seed */
    memcpy(&words[i], "Henge-rng-seed-v1", 17);
    i += 8;
    NODE("memory@70000000");
    CELL(3); CELL(ram > HV_LINUX_LOW_SIZE ? 32 : 16); CELL(0); /* reg */
    CELL(0); CELL(VMAPPLE_MEM); CELL(0); CELL(HV_LINUX_HELPER_OFFSET);
    if (ram > HV_LINUX_LOW_SIZE) {
        uint64_t extra = ram - HV_LINUX_LOW_SIZE;
        CELL(1); CELL(0x20000000); CELL(extra >> 32); CELL(extra);
    }
    CELL(2);
    NODE("cpus");
    for (int n = 0; n < cpus; n++) {
        char name[16];
        snprintf(name, sizeof name, "cpu@%d", n);
        NODE(name);
        CELL(3); CELL(4); CELL(0); CELL(n);
        CELL(2);
    }
    CELL(2);
    NODE("interrupt-controller@10000000");
    CELL(3); CELL(32); CELL(0);
    CELL(0); CELL(0x10000000); CELL(0); CELL(0x10000);
    CELL(0); CELL(0x10010000); CELL(0); CELL(cpus * 0x20000);
    CELL(2); CELL(2); CELL(9);
    static const char names[] = "reg\0rng-seed";
    size_t strings = i * 4, length = strings + sizeof names;
    memcpy(blob + strings, names, sizeof names);
    i = 0;
    CELL(0xd00dfeed); CELL(length); CELL(56); CELL(strings); CELL(40);
    CELL(17); CELL(16); CELL(0); CELL(sizeof names); CELL(strings - 56);
#undef NODE
#undef CELL
    return length;
}

static void check_arch_tree(void) {
    _Alignas(4) uint8_t original[1024], blob[1024], expected[1024];
    size_t n = arch_tree(original, 2, HV_LINUX_LOW_SIZE);
    for (int cpus = 1; cpus <= 4; cpus++) {
        for (uint64_t gb = 2; gb <= 16; gb++) {
            size_t size = arch_tree(expected, cpus, gb << 30);
            memcpy(blob, original, n);
            check("tree needs sufficient capacity without partial edits",
                  hv_arch_configure_fdt(blob, n, size - 1, gb << 30, cpus) && !memcmp(blob, original, n));
            check("tree matches CPU, interrupt and memory layout",
                  !hv_arch_configure_fdt(blob, n, size > n ? size : n, gb << 30, cpus) && !memcmp(blob, expected, size));
        }
    }
    memcpy(blob, original, n);
    blob[12] = 0xff;
    check("tree rejects an out-of-range strings block", hv_arch_configure_fdt(blob, n, sizeof blob, 3ull << 30, 2));
    memcpy(blob, original, n);
    char *cpu = memmem(blob, n, "cpu@1", 5);
    if (!cpu) exit(1);
    cpu[4] = '0';
    check("tree rejects duplicate CPUs", hv_arch_configure_fdt(blob, n, sizeof blob, 3ull << 30, 4));
}

/* The boot protocol and arbitration can be exercised with a tiny spinning
   kernel. The graphical smoke test uses the installed Omarchy disk. */
static void check_arch(const char *dir, const char *rom, const char *disk, const char *aux) {
    char image[256], tree[256], linux_disk[256], small_disk[256], error[256];
    snprintf(image, sizeof image, "%s/Image", dir);
    snprintf(tree, sizeof tree, "%s/test.dtb", dir);
    snprintf(linux_disk, sizeof linux_disk, "%s/arch", dir);
    snprintf(small_disk, sizeof small_disk, "%s/arch-small", dir);
    uint64_t header[10] = {0x14000000u, 0, sizeof header}; /* b . */
    memcpy((uint8_t *)header + 56, "ARM\x64", 4);
    uint8_t blob[72] = {0xd0, 0x0d, 0xfe, 0xed, 0, 0, 0, 72};
    memcpy(blob + 40, "Henge-rng-seed-v1", 17);
    write_file(image, header, sizeof header);
    write_file(tree, blob, sizeof blob);
    write_file(linux_disk, NULL, 8ull << 30);
    setenv("HV_ARCH_METAL", "0", 1);
    uint64_t ticket = 0, other = 0, generation = henge_vm_generation();
    struct stat original, current;
    check("Omarchy rejects an unformatted disk", henge_vm_prepare_arch(image, tree, NULL, linux_disk, NULL, 2048, 2, 1,
          &ticket, error, sizeof error) != 0 && !ticket && henge_vm_can_start() &&
          !stat(linux_disk, &current) && current.st_size == (8ll << 30));
    int fd = open(linux_disk, O_WRONLY);
    uint16_t magic = 0xef53;
    if (fd < 0 || pwrite(fd, &magic, 2, 1024 + 56) != 2 || fsync(fd) || fstat(fd, &original)) exit(1);
    close(fd);
    write_file(small_disk, NULL, 4ull << 30);
    fd = open(small_disk, O_WRONLY);
    if (fd < 0 || pwrite(fd, &magic, 2, 1024 + 56) != 2) exit(1);
    close(fd);
    check("Omarchy leaves a truncated disk untouched", henge_vm_prepare_arch(image, tree, NULL, small_disk, NULL, 2048, 2, 1,
          &ticket, error, sizeof error) != 0 && strstr(error, "ext4") && !ticket && henge_vm_can_start() &&
          !stat(small_disk, &current) && current.st_size == (4ll << 30));
    unlink(small_disk);
    check_arch_tree();
    const struct { uint64_t mb; int cpus; } invalid[] = {
        {0, 2}, {1024, 2}, {2560, 2}, {17408, 2}, {UINT64_MAX, 2}, {2048, 0}, {2048, 5}
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        check("Omarchy refuses unsupported resources before preparing a VM",
              henge_vm_prepare_arch(image, tree, NULL, linux_disk, NULL, invalid[i].mb, invalid[i].cpus, 0,
                                    &ticket, error, sizeof error) && !ticket && henge_vm_can_start());
    }
    _Alignas(4) uint8_t board[1024];
    size_t length = arch_tree(board, 2, HV_LINUX_LOW_SIZE);
    write_file(tree, board, length);
    for (int count = 1; count <= 4; count += 3) {
        uint64_t mb = count == 1 ? 3072 : 8192;
        if (henge_vm_prepare_arch(image, tree, NULL, linux_disk, NULL, mb, count, 0,
                                  &ticket, error, sizeof error)) { fprintf(stderr, "%s\n", error); exit(1); }
        HvVmapple *b = hv_vm_board();
        HvMachine *m = hv_vm_machine();
        uint64_t sectors;
        memcpy(&sectors, b->root_blk->vio.config, sizeof sectors);
        check("Omarchy grows in place and exposes the sparse disk on every boot",
              !stat(linux_disk, &current) && current.st_ino == original.st_ino &&
              current.st_blocks == original.st_blocks && current.st_size == (64ll << 30) &&
              sectors == (64ull << 30) / 512);
        check("configured CPUs start via PSCI", hv_vm_ncpus() == count && b->ncpus == count &&
              !b->cpu[0].off && (count == 1 || b->cpu[count - 1].off));
        uint64_t high = HV_LINUX_HIGH_MEM, size = (mb << 20) - HV_LINUX_LOW_SIZE;
        check("additional RAM leaves low RAM and the graphics aperture intact", b->ram_size == mb << 20 &&
              hv_phys_ptr(m, VMAPPLE_MEM, HV_LINUX_LOW_SIZE) == b->ram &&
              !hv_phys_ptr(m, VMAPPLE_MEM + HV_LINUX_LOW_SIZE, 1) && !hv_phys_ptr(m, high - 1, 1) &&
              hv_phys_ptr(m, high, size) == b->ram + HV_LINUX_LOW_SIZE && !hv_phys_ptr(m, high + size, 1));
        check("cancel releases configured VM", !henge_vm_finish_start(ticket, 0, error, sizeof error) &&
              henge_vm_can_start() && henge_vm_generation() == generation);
    }
    write_file(tree, blob, sizeof blob);
    check("unsupported custom tree suggests restoring default settings",
          henge_vm_prepare_arch(image, tree, NULL, linux_disk, NULL, 3072, 3, 0, &ticket, error, sizeof error) &&
          !ticket && strstr(error, "2 CPUs and 2 GB") && henge_vm_can_start());
    check("Omarchy rejects malformed device tree", henge_vm_prepare_arch(image, image, NULL, linux_disk, NULL, 2048, 2, 1,
          &ticket, error, sizeof error) != 0 && henge_vm_can_start());
    check("Omarchy rejects a malformed display bundle", henge_vm_prepare_arch(image, tree, image, linux_disk, NULL, 2048, 2, 1,
          &ticket, error, sizeof error) != 0 && henge_vm_can_start());
    if (truncate(linux_disk, 80ll << 30)) exit(1);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!attempt) setenv("HV_NO_ARCH_VULKAN", "1", 1);
        else unsetenv("HV_NO_ARCH_VULKAN");
        int rc = henge_vm_prepare_arch(image, tree, NULL, linux_disk, NULL, 2048, 2, attempt,
                                       &ticket, error, sizeof error);
        check("Omarchy prepares after a Mac", rc == 0 && ticket && henge_vm_state() == 3 && !henge_vm_can_start());
        if (rc) { fprintf(stderr, "%s\n", error); exit(1); }
        HvVmapple *b = hv_vm_board();
        check("Omarchy never shrinks a larger disk", b->root_blk->disk->size == (80ull << 30));
        check("Omarchy has its own sound setting", attempt ? (b->snd && b->snd->alsa_delay) : !b->snd);
        check("Omarchy has no Mac devices or auxiliary storage", b->linux_guest && b->root_blk && !b->aux_blk &&
              !b->pvg && !b->rom && !b->usb && !b->vt && !b->prefault_started);
        HvMachine *m = hv_vm_machine();
        check("Omarchy main RAM is separate from graphics", m->main_ram && m->main_ram->host == b->ram &&
              m->main_ram->size == (uint64_t)HV_LINUX_RAM_MB << 20);
#ifdef HENGE_VULKAN
        uint32_t id = 0, active = UINT32_MAX;
        check("Omarchy graphics probe works with or without a GPU", !hv_phys_read(m, HVK_MMIO, &id, sizeof id) &&
              id == (b->arch_vulkan ? HVK_MAGIC : 0));
        check("no graphics clients opened at boot", !hv_phys_read(m, HVK_MMIO + 8, &active, sizeof active) && !active);
        check("Omarchy maps just the requested graphics memory", (attempt || !b->arch_vulkan) &&
              hv_phys_ptr(m, HVK_BASE, HVK_CONTROL_SIZE + HVK_MEMORY_SIZE) == hv_arch_vulkan_shared(b->arch_vulkan) &&
              !hv_phys_ptr(m, HVK_BASE + HVK_CONTROL_SIZE + HVK_MEMORY_SIZE, 1));
#else
        check("build without Vulkan omits the graphics aperture", !b->arch_vulkan && !hv_ram_lookup(m, HVK_BASE));
#endif
        check("Omarchy receives a fresh seed", memcmp(b->ram + (64u << 20) + 40, blob + 40, 32) != 0);
        check("no concurrent Mac", henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error) != 0);
        check("no concurrent Omarchy", henge_vm_prepare_arch(image, tree, NULL, linux_disk, NULL, 2048, 2, 1,
              &other, error, sizeof error) != 0 && !other);
        check("cancel or run Omarchy", !henge_vm_finish_start(ticket, attempt, error, sizeof error));
        if (!attempt) check("cancelled Omarchy never ran", henge_vm_can_start() && henge_vm_generation() == generation);
    }
    check("Omarchy owns the engine", henge_vm_generation() == generation + 1 && !henge_vm_can_start());
    check_arch_mouse();
    check_arch_link();
    const uint8_t *pixels = NULL, *extra = NULL;
    int w = 0, h = 0, stride = 0;
    check("Omarchy waits for its first visible pixels", henge_vm_arch_frame(NULL, 0,
          &pixels, &w, &h, &stride) == 1 && !pixels);
    hv_vm_board()->ram[HV_LINUX_FB_OFFSET] = 0xff;
    check("Omarchy has a boot console", !henge_vm_arch_frame(NULL, 0, &pixels, &w, &h, &stride) &&
          w == HV_LINUX_WIDTH && h == HV_LINUX_HEIGHT && stride == w * 4);
    check("unchanged console skips its copy", henge_vm_arch_frame(pixels, (size_t)stride * h,
          &extra, &w, &h, &stride) == 1 && !extra);
    henge_vm_free_display(pixels);
    check("Omarchy can pause", !henge_vm_pause(error, sizeof error) && henge_vm_state() == 4);
    check("no Mac snapshot for Omarchy", henge_vm_save(image, "test", error, sizeof error) != 0);
    check("a paused Omarchy cannot be replaced", !henge_vm_can_start());
    check("Omarchy can continue", !henge_vm_continue());
    henge_vm_stop();
    for (int i = 0; i < 3000 && henge_vm_state() != 2; ++i) usleep(1000);
    check("stopped Omarchy releases the engine", henge_vm_can_start() && !henge_vm_arch_metal());
    check("Mac prepares after Omarchy", !henge_vm_prepare_start(rom, disk, aux, 1, 0, 64, 2, NULL, NULL, NULL,
          &ticket, error, sizeof error) && !hv_vm_board()->linux_guest && hv_vm_board()->aux_blk);
    HvVirtio *mouse = &hv_vm_board()->mouse->vio;
    mouse->config_write(mouse, 0, 0x11 | (HV_EV_ABS << 8), 2);
    check("Mac virtio mouse remains relative-only after Omarchy",
          hv_vm_board()->mouse->kind == HV_VINPUT_MOUSE && !mouse->config[2]);
    /* This address belongs to a different device on the Mac board. */
    HvMmio *mac_device = hv_mmio_lookup(hv_vm_machine(), VMAPPLE_AES_2);
    check("Mac restores its own device map after Omarchy", !hv_vm_board()->arch_vulkan &&
          mac_device && mac_device->opaque == hv_vm_board()->aes && !strcmp(mac_device->name, "aes2"));
    check("Mac ticket valid after switch", !henge_vm_finish_start(ticket, 0, error, sizeof error));
    unsetenv("HV_ARCH_METAL");
    unlink(linux_disk); unlink(image); unlink(tree);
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
    /* Warm libdispatch before counting workers. Pre-boot input is ignored. */
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ dispatch_semaphore_signal(ready); });
    dispatch_semaphore_wait(ready, DISPATCH_TIME_FOREVER);
    dispatch_release(ready);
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
    /* A progress bar should never allocate a gigabyte of zero pages. Use a
       small mapping so even a regression is safe to run on a developer Mac. */
    for (int file = 0; file <= 1; file++) {
        if (file) setenv("HV_RAM_FILE", ram, 1);
        else unsetenv("HV_RAM_FILE");
        uint32_t spin = 0x14000000;
        write_file(rom, &spin, sizeof spin);
        uint64_t ticket = 0;
        if (henge_vm_prepare_start(rom, disk, aux, 1, 0, 64, 2, NULL, NULL, NULL,
                                   &ticket, error, sizeof error)) exit(1);
        HvVmapple *b = hv_vm_board();
        check("no guest RAM prefill during loading", !b->prefault_started);
        check("requested RAM backing", (b->ram_fd >= 0) == file);
        uint64_t *q = (uint64_t *)(b->ram + (48 << 20));
        q[0] = 0x10002; q[1] = 0xfffffe0001000000ull; q[2] = VMAPPLE_MEM; q[3] = b->ram_size;
        q[5] = VMAPPLE_MEM + (8 << 20); q[7] = 7680; q[8] = 1920; q[9] = 1320; q[10] = 32;
        HvBootDisplay frame;
        check("find boot display on a populated page", !hv_vm_boot_display(&frame) &&
              frame.pixels == b->ram + (8 << 20) && frame.width == 1920 && frame.height == 1320 && frame.stride == 7680);
        size_t pages = b->ram_size / getpagesize();
        char *seen = malloc(pages);
        if (!seen || mincore(b->ram, b->ram_size, seen)) exit(1);
        size_t touched = 0;
        for (size_t p = 0; p < pages; p++) touched += !!(seen[p] & MINCORE_INCORE);
        free(seen);
        check("boot display leaves unused RAM untouched", touched < pages / 4);
        q[7] = 0;
        check("cached display rechecks its stride", hv_vm_boot_display(&frame) < 0);
        q[7] = 7680;
        q[5] = VMAPPLE_MEM + b->ram_size - 16;
        check("cached display rechecks its extent", hv_vm_boot_display(&frame) < 0);
        check("discard prepared Mac without running", !henge_vm_finish_start(ticket, 0, error, sizeof error) &&
              henge_vm_generation() == 0 && henge_vm_can_start());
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
        henge_vm_key_hid(0xe4, 0);
        henge_vm_key(42, 0);
        henge_vm_mouse_button(1, 0);
        henge_vm_touch(1, 2, 0, 0, 1);
        henge_vm_scroll_pair(14, 2, 0, 0, 0, 2);
        henge_vm_touch_button(0);
        usleep(250000);
        check("background input cleanup cannot wake a sleeping Mac", henge_vm_sleeping() && henge_vm_state() == 1);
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
        enum { relaunch, failed_wake, in_place, interrupt, failed_write, late_path, inactive_input, inactive_timeout, alarm_wake };
        for (int mode = relaunch; mode <= alarm_wake; mode++) {
            if (mode == failed_wake && geteuid() == 0) continue;
            int rc;
            if (mode == inactive_timeout) setenv("HV_SLEEP_TIMEOUT", "0.35", 1);
            if (mode == alarm_wake) {
                uint64_t ticket = 0;
                rc = henge_vm_prepare_start(rom, disk, aux, 1, 0, 64, 2, NULL, NULL, NULL, &ticket, error, sizeof error);
                if (!rc) {
                    HvPl031 *rtc = hv_vm_board()->rtc;
                    rtc->mr = (uint32_t)(time(NULL) + rtc->offset + 2);
                    rc = henge_vm_finish_start(ticket, 1, error, sizeof error);
                }
            } else rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error);
            check("sleep recovery boot", rc == 0);
            if (rc) break;
            check("new Mac has no old wake reason", !henge_vm_last_wake());
            uint64_t generation = henge_vm_generation();
            if (mode == inactive_input || mode == inactive_timeout) henge_vm_allow_wake(0);
            if (mode == late_path) {
                for (int n = 0; n < 3000 && !henge_vm_sleeping(); n++) usleep(1000);
                usleep(50000);
                check("sleep can precede save registration", henge_vm_sleeping() && !henge_vm_sleep_save_status());
            }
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
            if (mode == inactive_input || mode == inactive_timeout) {
                if (mode == inactive_input) {
                    henge_vm_key_hid(4, 1);
                    henge_vm_key_hid(4, 0);
                }
                usleep(450000);
                check("background input and deadlines cannot retire a sleeping Mac's save",
                      henge_vm_sleeping() && henge_vm_sleep_save_status() == 2 &&
                      access(snap, F_OK) == 0 && ((volatile uint64_t *)hv_vm_board()->ram)[1] == 0);
                henge_vm_allow_wake(1);
                if (mode == inactive_input) {
                    usleep(50000);
                    check("foreground does not replay stray background input", henge_vm_sleeping());
                }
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
                if (mode != alarm_wake && mode != inactive_timeout) henge_vm_key_hid(4, 1);
                for (int n = 0; n < 3000 && henge_vm_sleeping(); n++) usleep(1000);
                check("input or alarm wakes the same machine", !henge_vm_sleeping() && henge_vm_generation() == generation);
            }
            if (mode == inactive_timeout) unsetenv("HV_SLEEP_TIMEOUT");
            volatile uint64_t *markers = (volatile uint64_t *)hv_vm_board()->ram;
            for (int n = 0; markers && n < 3000 && markers[1] != 99; n++) usleep(1000);
            check("RAM survives and the guest runs its wake entry", markers && markers[0] == 42 && markers[1] == 99);
            const char *why = mode == relaunch || mode == failed_wake ? "sleep recovery" :
                              mode == alarm_wake ? "RTC alarm" : mode == inactive_timeout ? "HV_SLEEP_TIMEOUT" : "input";
            check("last wake names the source committed by Henge", henge_vm_last_wake() && !strcmp(henge_vm_last_wake(), why));
            check("no stale save follows a wake", henge_vm_sleep_save_status() == 0 && access(snap, F_OK) != 0 && access(part, F_OK) != 0);
            henge_vm_stop();
            for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
            check("recovered Mac stops", henge_vm_state() == 2);
        }
    }
    /* A final write failure must not look like a clean shutdown or trigger an automatic reboot.
       The guest spins in RAM, so replacing its file descriptor targets only the final flush. */
    for (int i = 0; i < 2; i++) {
        uint32_t loop = 0x14000000;
        write_file(rom, &loop, sizeof loop);
        int rc = henge_vm_boot(rom, disk, aux, 1, 0, 64, 2, error, sizeof error);
        check("shutdown fault test starts", rc == 0);
        if (rc) continue;
        int fds[2];
        int fd = (i ? hv_vm_board()->aux_blk : hv_vm_board()->root_blk)->disk->fd;
        if (pipe(fds) || dup2(fds[0], fd) < 0) exit(1);
        close(fds[0]);
        close(fds[1]);
        hv_machine_halt(hv_vm_machine(), i ? HV_HALT_RESET : HV_HALT_SHUTDOWN);
        for (int n = 0; n < 3000 && henge_vm_state() != 2; n++) usleep(1000);
        check("failed final flush is reported", henge_vm_state() == 2 && henge_vm_exit_outcome() == HENGE_VM_OUTCOME_ERROR &&
              strstr(henge_vm_exit_reason(), "disk") != NULL);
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
        /* This guest only writes RAM. Simulate a volume that refuses to
           flush, first on the system disk and then on auxiliary storage. */
        for (int i = 0; i < 2; i++) {
            HvDisk *d = (i ? hv_vm_board()->aux_blk : hv_vm_board()->root_blk)->disk;
            int fds[2], saved = d->fd;
            if (pipe(fds)) exit(1);
            d->fd = fds[0];
            check("failed disk flush can pause in memory", henge_vm_pause(error, sizeof error) == 0);
            d->fd = saved;
            close(fds[0]);
            close(fds[1]);
            check("failed flush cannot publish a save", henge_vm_save(snap, "test", error, sizeof error) != 0 &&
                  strstr(error, "disk") && access(snap, F_OK) != 0);
            check("failed flush can resume for retry", henge_vm_continue() == 0);
        }
        /* Withdraw just one automatic save. In every phase the VM remains
           paused and an explicit save or a foreground return can follow. */
        char partial[310];
        snprintf(partial, sizeof partial, "%s.part", snap);
        const char *part_path = partial;
        uint64_t active = henge_vm_generation(), written = 0;
        check("app switch pauses the Mac", henge_vm_pause(error, sizeof error) == 0);
        check("a previous switch cannot save another Mac",
              henge_vm_save_automatic(snap, "test", active - 1, ^{ return 0; }, &written, error, sizeof error) == 1 &&
              written == 0 && access(partial, F_OK) != 0);
        check("return before opening the file",
              henge_vm_save_automatic(snap, "test", active, ^{ return 1; }, &written, error, sizeof error) == 1 &&
              written == 0 && access(partial, F_OK) != 0);
        rc = henge_vm_save_automatic(snap, "test", active, ^{
            struct stat st;
            return stat(part_path, &st) == 0 && st.st_size > 0;
        }, &written, error, sizeof error);
        check("return between RAM batches drains and removes the partial file",
              rc == 1 && written > 0 && henge_vm_state() == 4 && access(partial, F_OK) && access(snap, F_OK));
        /* Fail at the last start gate, after all workers are created. No
           save exists to fall back to. The same RAM must remain saveable. */
        volatile uint64_t *paused_count = (volatile uint64_t *)hv_vm_board()->ram;
        uint64_t before_retry = *paused_count;
        check("failed restart retains the unsaved Mac", hv_vm_continue(snap) == -2 && hv_vm_paused() &&
              hv_virtio_blk_idle(hv_vm_board()->root_blk) && hv_virtio_blk_idle(hv_vm_board()->aux_blk));
        usleep(10000);
        check("no guest ran during the failed restart", *paused_count == before_retry && henge_vm_generation() == active);
        __block int complete = 0;
        rc = henge_vm_save_automatic(snap, "test", active, ^{
            return henge_vm_saved_ok(part_path, "test", NULL, NULL) == 0 && ++complete == 2;
        }, &written, error, sizeof error);
        check("return after sync and before rename",
              rc == 1 && complete == 2 && written > 0 && access(partial, F_OK) && access(snap, F_OK));
        check("another absence can still save the same paused Mac",
              henge_vm_save_automatic(snap, "test", active, ^{ return 0; }, &written, error, sizeof error) == 0 &&
              written > 0 && henge_vm_saved_ok(snap, "test", NULL, NULL) == 0);
        check("late cancellation preserves publication",
              henge_vm_save_automatic(snap, "test", active, ^{ return 1; }, &written, error, sizeof error) == 1 &&
              henge_vm_saved_ok(snap, "test", NULL, NULL) == 0);
        check("return consumes the published save once", henge_vm_continue() == 0 && access(snap, F_OK) &&
              henge_vm_continue() != 0 && henge_vm_state() == 1);
        /* Pause between the two halves of the delayed Control-click, with
           another button and two fingers already held. */
        HvXhci *usb = hv_vm_board()->usb;
        HvVirtioInput *mouse = hv_vm_board()->mouse;
        henge_vm_scroll_pair(14, 0, 1500, 2600, 1000, 100);
        henge_vm_mouse_button(2, 1);
        henge_vm_mouse_button(1, 1);
        int held = 0;
        for (int n = 0; n < 1000 && !held; n++) {
            pthread_mutex_lock(&usb->mu);
            held = usb->state[0] & 16;
            pthread_mutex_unlock(&usb->mu);
            if (!held) usleep(100);
        }
        check("Control-click started", held);
        henge_vm_mouse_button(1, 0);
        rc = henge_vm_suspend(snap, "test", error, sizeof error);
        if (rc) fprintf(stderr, "suspend: %s\n", error);
        check("suspend saves", rc == 0 && henge_vm_state() == 4 && access(snap, F_OK) == 0);
        int left = 0, middle = -1;
        for (uint32_t i = mouse->head; i != mouse->tail; i++) {
            HvInputEvent e = mouse->ring[i % HV_VINPUT_RING];
            if (e.type == HV_EV_KEY && e.code == HV_BTN_LEFT) left = e.value;
            if (e.type == HV_EV_KEY && e.code == HV_BTN_MIDDLE) middle = e.value;
        }
        check("pause releases all buttons and Control", left == 0 && middle == 0 && usb->state[0] == 0);
        check("pause ends two-finger scroll", usb->tp_rlen[(usb->tp_rtail - 1) % HV_TP_REPORTS] == 12);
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
        uint64_t ticket = 0, generation_before = henge_vm_generation();
        __block uint64_t loaded = 0;
        rc = henge_vm_prepare_start(rom, disk, aux, 1, 0, 64, 2, snap, "test", ^int(uint64_t read, uint64_t size) {
            check("startup progress stays in bounds", read >= loaded && read <= size && size == bytes);
            check("UI can check a machine that's still loading", henge_vm_state() == 3 && !henge_vm_can_start());
            loaded = read;
            return read == size;
        }, &ticket, error, sizeof error);
        check("cancelling during loading keeps a whole save", rc != 0 && !ticket && loaded == bytes &&
              henge_vm_can_start() && henge_vm_saved_ok(snap, "test", NULL, NULL) == 0);
        rc = henge_vm_prepare_start(rom, disk, aux, 1, 0, 64, 2, snap, "test", NULL, &ticket, error, sizeof error);
        check("prepared Mac waits for foreground before touching disk", !rc && ticket && henge_vm_state() == 3 &&
              !henge_vm_can_start() && henge_vm_generation() == generation_before &&
              henge_vm_saved_ok(snap, "test", NULL, NULL) == 0);
        check("a Mac paused during boot still needs its boot scan", !hv_vm_boot_watch_complete());
        uint64_t previous_ticket = ticket;
        if (!rc) {
            usleep(10000);
            check("prepared Mac cannot run ahead", *(volatile uint64_t *)hv_vm_board()->ram == c2);
            check("abandoning a prepared launch keeps the save", !henge_vm_finish_start(ticket, 0, error, sizeof error) &&
                  henge_vm_can_start() && henge_vm_saved_ok(snap, "test", NULL, NULL) == 0);
        }
        rc = henge_vm_prepare_start(rom, disk, aux, 1, 0, 64, 2, snap, "test", NULL, &ticket, error, sizeof error);
        check("an old window cannot cancel or start the next Mac", !rc && ticket != previous_ticket &&
              henge_vm_finish_start(previous_ticket, 0, error, sizeof error) != 0 &&
              henge_vm_finish_start(previous_ticket, 1, error, sizeof error) != 0 && henge_vm_state() == 3);
        if (rc == 0) rc = henge_vm_finish_start(ticket, 1, error, sizeof error);
        check("a start ticket is single use", henge_vm_finish_start(ticket, 1, error, sizeof error) != 0 &&
              henge_vm_generation() == generation_before + 1);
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
        rc |= henge_vm_pause(error, sizeof error);
        hv_vm_end_boot_watch(); /* simulate saving an already booted desktop */
        uint32_t display[] = {1, 0, 0, 0, (VMAPPLE_MEM + (20 << 20)) >> 14};
        setenv("HV_HZ", "30", 1);
        hv_pvg_lite_command(hv_vm_board()->pvg, display, sizeof display);
        check("guest sees the selected refresh rate", hv_pvg_lite_display_hz(hv_vm_board()->pvg) == 30);
        rc |= henge_vm_save(snap, "test", error, sizeof error);
        setenv("HV_HZ", "60", 1);
        c2 = *(volatile uint64_t *)hv_vm_board()->ram;
        henge_vm_stop();
        /* Flip individual bits without changing any lengths, tags or page
           bitmaps. Restore the original byte after each failed start. */
        int saved = open(snap, O_RDWR);
        off_t length = lseek(saved, 0, SEEK_END);
        uint8_t *copy = length > 0 ? malloc((size_t)length) : NULL;
        if (!copy || pread(saved, copy, length, 0) != length) exit(1);
        uint32_t header_bytes;
        memcpy(&header_bytes, copy + 12, sizeof header_bytes);
        uint8_t *raw_page = memmem(copy, length, pattern + span + page, 128);
        uint8_t *board = memmem(copy + header_bytes, length - header_bytes, "BORD", 4);
        if (!raw_page || !board || memcmp(copy + header_bytes, "CPU ", 4)) exit(1);
        struct { const char *what; uint8_t *byte; uint8_t mask; } damage[] = {
            {"corrupt CPU state cannot run", copy + header_bytes + 16, 1},
            {"corrupt device state cannot run", board + 16, 1},
            {"corrupt RAM cannot run", raw_page, 1},
            {"damaged completion flag is detected", copy + length - 12, 1},
            {"clearing the checksum flag cannot bypass checks", copy + length - 12, 2}
        };
        for (size_t i = 0; i < sizeof damage / sizeof damage[0]; i++) {
            uint8_t *byte = damage[i].byte, damaged = *byte ^ damage[i].mask;
            check("simulate damage without truncation", pwrite(saved, &damaged, 1, byte - copy) == 1);
            ticket = 0;
            int damaged_rc = henge_vm_prepare_start(rom, disk, aux, 1, 0, 64, 2, snap, "test", NULL,
                                                     &ticket, error, sizeof error);
            check(damage[i].what, damaged_rc && !ticket && strstr(error, "damaged") &&
                  henge_vm_can_start() && access(snap, F_OK) == 0);
            if (ticket) henge_vm_finish_start(ticket, 0, error, sizeof error);
            check("restore original test byte", pwrite(saved, byte, 1, byte - copy) == 1);
        }
        free(copy);
        close(saved);
        rc |= henge_vm_resume(rom, disk, aux, 1, 0, 64, 2, snap, "test", error, sizeof error);
        if (rc) fprintf(stderr, "resume: %s\n", error);
        check("resume starts the saved Mac without sound", rc == 0 && henge_vm_state() == 1 && !hv_vm_board()->snd);
        check("resume reports the saved display rate even after settings change", henge_vm_display_hz() == 30);
        check("restore does not dirty the holes between saved pages", !hv_vm_board()->prefault_started);
        check("a saved desktop does not scan live RAM again", hv_vm_boot_watch_complete());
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
    check_arch(dir, rom, disk, aux);
    hv_vm_destroy();
    atomic_store(&reader_done, 1);
    pthread_join(reader, NULL);
    hv_jit_region_close(&jit);
    unlink(rom); unlink(disk); unlink(aux); rmdir(dir);
    printf("VM lifecycle: power cycles, failed starts, Pause and sleep recovery, %d failures\n", failures);
    return failures != 0;
}
