/* PID 1 for the Omarchy display initramfs. Mount the compatible
   guest components for this boot only. Never replace a file on the disk.
   A customized pair, or an older Henge without this bundle, uses the guest's
   own desktop. The Omarchy service adds two pacman hooks on compatible guests. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>
#include <zlib.h>

/* fs/ext4/ext4.h keeps this one to itself. e2fsprogs has the same copy. */
#define EXT4_IOC_RESIZE_FS _IOW('f', 16, uint64_t)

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
    dprintf(serial, "henge: Omarchy startup failed at %s (errno %d)\n", action, errno);
    perror(action);
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/* Size and CRC distinguish the released Omarchy image from locally edited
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
    if (mkdir(USER_WANTS, 0755) ||
        unit(UNITS "/henge-display.path",
             "[Unit]\nAfter=" USER_RUNTIME "\n"
             "[Path]\nPathExistsGlob=/run/user/1000/wayland-*\n") ||
        unit(UNITS "/henge-display.service",
             "[Service]\nType=oneshot\nRemainAfterExit=yes\nExecStart=/usr/bin/umount -l /usr/bin/labwc\n") ||
        symlink("../henge-display.path", USER_WANTS "/henge-display.path") ||
        !overlay("/labwc", LABWC)) {
        unlink(USER_WANTS "/henge-display.path");
        return;
    }
    dprintf(serial, "henge: fitting windows to the visible Wayland area\n");
}

/* Start before the auto-login, with /proc, /dev and the package database
   available. Only the original Henge session opts into the Omarchy hooks. */
static void session(void) {
    if (mount("tmpfs", "/newroot/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=20%") ||
        mkdir("/newroot/run/systemd", 0755) || mkdir(UNITS, 0755)) return;
    if (matches("/newroot/usr/local/bin/henge-session", 2256, 0x0852483f) &&
        !mkdir("/newroot/run/henge-omarchy", 0755) &&
        overlay("/henge-omarchy", "/newroot/run/henge-omarchy") &&
        !mkdir(UNITS "/getty@tty1.service.wants", 0755) &&
        !unit(UNITS "/henge-omarchy.service",
              "[Unit]\nBefore=getty@tty1.service\nAfter=local-fs.target\n"
              "[Service]\nType=oneshot\nRemainAfterExit=yes\n"
              "ExecStart=/usr/bin/bash /run/henge-omarchy/overlay.sh boot\n"))
        symlink("../henge-omarchy.service", UNITS "/getty@tty1.service.wants/henge-omarchy.service");
    window_manager();
}

/* The Omarchy image inherits the original private Zink. Leave
   custom drivers and the system Mesa alone. Drop unused files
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
    if (!matches(PANEL, 68736, 0x4fcd19d4) || !matches(COMPOSITOR, 1584768, 0xe161bd0c)) {
        dprintf(serial, "henge: using installed Omarchy desktop\n");
        return;
    }
    if (overlay("/libwlroots-0.20.so", COMPOSITOR)) {
        if (overlay("/henge-helper", PANEL)) {
            dprintf(serial, "henge: adaptive Wayland display and panel mounted\n");
            session();
            return;
        }
        umount(COMPOSITOR);
    }
    dprintf(serial, "henge: display mount unavailable, using installed desktop\n");
}

/* The app enlarges the sparse disk.img before a start. Extend ext4 over the
   new space while it is mounted, as resize2fs would. This allocates nothing
   from the old space, so a full disk can grow too. The kernel journals each
   step, and a boot that is cut short continues here next time. */
static void grow(int root, uint64_t bytes) {
    struct statfs before, after;
    if (fstatfs(root, &before)) return;
    uint64_t blocks = bytes / before.f_bsize; /* the current size is a no-op */
    if (ioctl(root, EXT4_IOC_RESIZE_FS, &blocks))
        dprintf(serial, "henge: the Omarchy disk kept its size (errno %d)\n", errno);
    else if (!fstatfs(root, &after) && after.f_blocks != before.f_blocks)
        dprintf(serial, "henge: Omarchy disk grown to %llu MiB\n", (unsigned long long)(bytes >> 20));
}

/* Files deleted in the last session give their space back to the iPad here.
   Mounting with "discard" does that too, but repeats the trim up to the end
   of the free run for every small file in a removed package. */
static void storage(void) {
    uint64_t bytes = 0;
    struct fstrim_range free_space = {.len = UINT64_MAX, .minlen = 1 << 20};
    int disk = open("/dev/vda", O_RDONLY | O_CLOEXEC);
    int root = open("/newroot", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root >= 0) {
        if (disk >= 0 && !ioctl(disk, BLKGETSIZE64, &bytes)) grow(root, bytes);
        ioctl(root, FITRIM, &free_space); /* EOPNOTSUPP without discards */
        close(root);
    }
    if (disk >= 0) close(disk);
}

int main(void) {
    if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, NULL)) fatal("mount /dev");
    int fd = open("/dev/ttyAMA0", O_WRONLY | O_CLOEXEC | O_NOCTTY);
    if (fd >= 0) serial = fd;
    /* The virtio block device may appear after PID 1 is started. */
    for (unsigned i = 0; access("/dev/vda", F_OK) && i < 500; ++i) usleep(20000);
    if (mount("/dev/vda", "/newroot", "ext4", 0, NULL)) fatal("mount Omarchy disk");
    storage();
    graphics();
    display();
    if (mount("/dev", "/newroot/dev", NULL, MS_MOVE, NULL)) fatal("move /dev");
    if (chdir("/newroot") || mount(".", "/", NULL, MS_MOVE, NULL) || chroot(".") || chdir("/"))
        fatal("switch root");
    execl("/sbin/init", "/sbin/init", NULL);
    fatal("start systemd");
}
