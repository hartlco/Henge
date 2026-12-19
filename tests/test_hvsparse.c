#include "hvsparse.h"

#include <assert.h>
#include <compression.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Only the packer's lseek is redirected. Exercise both an unsupported
   sparse extent query and a real read failure on an otherwise good disk. */
static int fault, fail_at;
off_t test_sparse_seek(int fd, off_t from, int how) {
    if (fault && how == fail_at) {
        errno = fault;
        return -1;
    }
    return lseek(fd, from, how);
}

static int file(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    return fd;
}

static void unchanged(const char *path) {
    int fd = open(path, O_RDONLY);
    char bytes[16];
    assert(fd >= 0 && read(fd, bytes, sizeof bytes) == 4 && !memcmp(bytes, "keep", 4));
    close(fd);
}

static void change_disk(uint64_t at, uint64_t size, void *ctx) {
    (void)at;
    int fd = open(ctx, O_WRONLY);
    assert(fd >= 0 && ftruncate(fd, (off_t)size + 512) == 0);
    close(fd);
}

static void check_seed(int fd, off_t length, off_t size) {
    uint8_t *input = malloc(length), *xz = malloc(length + 1024);
    assert(input && xz && pread(fd, input, length, 0) == length);
    size_t n = compression_encode_buffer(xz, length + 1024, input, length, NULL, COMPRESSION_LZMA);
    assert(n > 32);
    int archive = file("seed.xz");
    assert(write(archive, xz, n) == (ssize_t)n);
    assert(hv_sparse_install_xz("seed.xz", "copy", size, NULL) != 0);
    unchanged("copy");
    assert(hv_sparse_install_xz("seed.xz", "new", size + 1, NULL) != 0);
    assert(hv_sparse_install_xz("seed.xz", "new", size, ^int(uint64_t done, uint64_t total) {
        assert(done <= total && total == n);
        return 1;
    }) != 0);
    assert(access("new", F_OK) != 0);
    assert(!hv_sparse_install_xz("seed.xz", "new", size, NULL));
    int result = open("new", O_RDONLY);
    char bytes[4];
    assert(result >= 0 && lseek(result, 0, SEEK_END) == size);
    assert(pread(result, bytes, 4, size - 4) == 4 && !memcmp(bytes, "data", 4));
    close(result);
    assert(!unlink("new"));
    assert(write(archive, "x", 1) == 1);
    assert(hv_sparse_install_xz("seed.xz", "new", size, NULL) != 0);
    assert(!ftruncate(archive, n - 6));
    assert(hv_sparse_install_xz("seed.xz", "new", size, NULL) != 0);
    assert(access("new", F_OK) != 0);
    close(archive);
    unlink("seed.xz");
    free(xz);
    free(input);
}

int main(void) {
    char dir[] = "/tmp/henge-sparse.XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    int fd = file("disk");
    const off_t size = (24 << 20) + 99;
    assert(!ftruncate(fd, size));
    assert(pwrite(fd, "boot", 4, 17) == 4 && pwrite(fd, "data", 4, size - 4) == 4);
    close(fd);
    fd = file("backup");
    assert(write(fd, "keep", 4) == 4);
    close(fd);
    fault = EIO;
    fail_at = SEEK_DATA;
    assert(hv_sparse_pack("disk", "backup") != 0);
    unchanged("backup");
    fail_at = SEEK_HOLE;
    assert(hv_sparse_pack("disk", "backup") != 0);
    unchanged("backup");
    assert(link("disk", "alias") == 0 && hv_sparse_pack("disk", "alias") != 0);
    assert(!unlink("alias"));
    for (int i = 0; i < 3; i++) {
        fault = i == 0 ? 0 : EINVAL;
        fail_at = i == 1 ? SEEK_DATA : SEEK_HOLE;
        assert(!hv_sparse_pack("disk", "backup"));
        assert(!hv_sparse_unpack("backup", "copy", NULL, NULL));
        fd = open("copy", O_RDONLY);
        assert(fd >= 0 && lseek(fd, 0, SEEK_END) == size);
        char bytes[4];
        assert(pread(fd, bytes, 4, 17) == 4 && !memcmp(bytes, "boot", 4));
        assert(pread(fd, bytes, 4, 10 << 20) == 4 && !memcmp(bytes, "\0\0\0\0", 4));
        assert(pread(fd, bytes, 4, size - 4) == 4 && !memcmp(bytes, "data", 4));
        close(fd);
    }
    fault = 0;
    fd = file("copy");
    assert(write(fd, "keep", 4) == 4);
    close(fd);
    fd = open("backup", O_RDWR);
    assert(fd >= 0);
    off_t end = lseek(fd, 0, SEEK_END);
    assert(end > 64);
    check_seed(fd, end, size);
    off_t flips[] = {8, 16, 32 + 17, end - 17, end - 16, end - 9};
    for (size_t i = 0; i < sizeof flips / sizeof *flips; i++) {
        uint8_t byte;
        assert(pread(fd, &byte, 1, flips[i]) == 1);
        uint8_t bad = byte ^ 1;
        assert(pwrite(fd, &bad, 1, flips[i]) == 1);
        assert(hv_sparse_unpack("backup", "copy", NULL, NULL) != 0);
        unchanged("copy");
        assert(pwrite(fd, &byte, 1, flips[i]) == 1);
    }
    /* Earlier writers left the final offset at zero. */
    uint64_t legacy = 0;
    assert(pwrite(fd, &legacy, 8, end - 16) == 8);
    close(fd);
    assert(!hv_sparse_unpack("backup", "classic", NULL, NULL));
    assert(!unlink("classic"));
    fd = open("backup", O_WRONLY | O_APPEND);
    assert(fd >= 0 && write(fd, "trailing", 8) == 8);
    close(fd);
    assert(hv_sparse_unpack("backup", "copy", NULL, NULL) != 0);
    unchanged("copy");
    assert(truncate("backup", 40) == 0);
    assert(hv_sparse_unpack("backup", "copy", NULL, NULL) != 0);
    unchanged("copy");
    assert(hv_sparse_pack_progress("disk", "copy", change_disk, "disk") != 0);
    unchanged("copy");
    unlink("disk");
    unlink("backup");
    unlink("copy");
    assert(!chdir("/") && !rmdir(dir)); /* no partial files left */
    puts("Sparse backup and restore, short reads and volume errors passed");
    return 0;
}
