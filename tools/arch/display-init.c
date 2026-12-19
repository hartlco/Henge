/* PID 1 for the optional Arch display initramfs. Mount the compatible
   guest components for this boot only. Never replace a file on the disk.
   A customized pair, or an older Henge without this bundle, uses the guest's
   own desktop. No installer, network, or writable update directory required. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define COMPOSITOR "/newroot/usr/local/lib/henge/libwlroots-0.20.so"
#define PANEL "/newroot/usr/local/bin/henge-helper"
#define LABWC "/newroot/usr/bin/labwc"
#define ZINK "/newroot/usr/local/lib/henge/gl/lib/libgallium-25.1.9.so"
#define GPU_CHECK "/newroot/usr/local/bin/henge-gpu"
#define UNITS "/newroot/run/systemd/system"
#define USER_RUNTIME "user-runtime-dir@1000.service"
#define USER_WANTS UNITS "/" USER_RUNTIME ".wants"

static int serial = STDERR_FILENO;

static void fatal(const char *action) {
    dprintf(serial, "henge: Arch startup failed at %s (errno %d)\n", action, errno);
    perror(action);
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/* Size and CRC distinguish the two released builds from locally edited
   components. All code loaded over them is part of the signed app. */
static int matches(const char *path, off_t size, uLong checksum) {
    struct stat st;
    if (lstat(path, &st) || !S_ISREG(st.st_mode) || st.st_size != size) return 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 0;
    unsigned char buf[32768];
    uLong crc = crc32(0, NULL, 0);
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) crc = crc32(crc, buf, n);
    close(fd);
    return n == 0 && crc == checksum;
}

static int overlay(const char *file, const char *path) {
    if (mount(file, path, NULL, MS_BIND, NULL)) return 0;
    if (!mount(NULL, path, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NODEV | MS_NOSUID, NULL)) return 1;
    umount(path);
    return 0;
}

static int unit(const char *file, const char *contents) {
    FILE *f = fopen(file, "wx");
    if (!f) return -1;
    int ok = fputs(contents, f) >= 0;
    return fclose(f) || !ok ? -1 : 0;
}

/* The window manager belongs to pacman. Make the stock package accessible
   again as soon as the first compositor has started. Its existing mapping
   lasts until logout. Both units live in the volatile /run filesystem.
   Start the path watch *after* logind mounts /run/user/1000. Starting it
   at multi-user.target can put the watch underneath the new tmpfs. */
static void window_manager(void) {
    if (!matches(LABWC, 593064, 0x739a4daa) ||
        !access("/newroot/home/arch/.config/henge-software", F_OK)) return;
    if (mount("tmpfs", "/newroot/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=20%")) return;
    if (mkdir("/newroot/run/systemd", 0755) || mkdir(UNITS, 0755) ||
        mkdir(USER_WANTS, 0755) ||
        unit(UNITS "/henge-display.path",
             "[Unit]\nAfter=" USER_RUNTIME "\n"
             "[Path]\nPathExistsGlob=/run/user/1000/wayland-*\n") ||
        unit(UNITS "/henge-display.service",
             "[Service]\nType=oneshot\nRemainAfterExit=yes\nExecStart=/usr/bin/umount -l /usr/bin/labwc\n") ||
        symlink("../henge-display.path", USER_WANTS "/henge-display.path") ||
        !overlay("/labwc", LABWC)) {
        umount("/newroot/run");
        return;
    }
    dprintf(serial, "henge: fitting windows to the visible Wayland area\n");
}

/* Installer 1.0.0-2 has the original private Zink. Leave custom drivers,
   Arch's system Mesa and software-only images alone. Drop unused files
   from the initramfs before handing the machine over to systemd. */
static void graphics(void) {
    if (matches(ZINK, 20071536, 0x75de67ab) && overlay("/libgallium.so", ZINK)) {
        dprintf(serial, "henge: OpenGL driver update mounted\n");
        if (matches(GPU_CHECK, 68608, 0x025261c7) && overlay("/henge-gpu", GPU_CHECK)) return;
    } else {
        unlink("/libgallium.so");
    }
    unlink("/henge-gpu");
}

static void display(void) {
    if (!(matches(PANEL, 68736, 0x4fcd19d4) && matches(COMPOSITOR, 1584768, 0xe161bd0c)) &&
        !(matches(PANEL, 68720, 0xe46f8827) && matches(COMPOSITOR, 1584656, 0x67441e61))) {
        dprintf(serial, "henge: using installed Arch desktop\n");
        return;
    }
    if (overlay("/libwlroots-0.20.so", COMPOSITOR)) {
        if (overlay("/henge-helper", PANEL)) {
            dprintf(serial, "henge: adaptive Wayland display and panel mounted\n");
            window_manager();
            return;
        }
        umount(COMPOSITOR);
    }
    dprintf(serial, "henge: display mount unavailable, using installed desktop\n");
}

int main(void) {
    if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, NULL)) fatal("mount /dev");
    int fd = open("/dev/ttyAMA0", O_WRONLY | O_CLOEXEC | O_NOCTTY);
    if (fd >= 0) serial = fd;
    /* The virtio block device may appear after PID 1 is started. */
    for (unsigned i = 0; access("/dev/vda", F_OK) && i < 500; ++i) usleep(20000);
    if (mount("/dev/vda", "/newroot", "ext4", 0, NULL)) fatal("mount Arch disk");
    graphics();
    display();
    if (mount("/dev", "/newroot/dev", NULL, MS_MOVE, NULL)) fatal("move /dev");
    if (chdir("/newroot") || mount(".", "/", NULL, MS_MOVE, NULL) || chroot(".") || chdir("/"))
        fatal("switch root");
    execl("/sbin/init", "/sbin/init", NULL);
    fatal("start systemd");
}
