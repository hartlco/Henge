#include "arch_archive.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <zip.h>

#define CHUNK (1u << 20)

static int write_all(int fd, const uint8_t *p, size_t count) {
    while (count) {
        ssize_t n = write(fd, p, count);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        count -= (size_t)n;
    }
    return 0;
}

int hv_arch_extract(const char *archive, const char *directory, int boot_only,
                    int (^progress)(uint64_t, uint64_t)) {
    static const char *const names[] = {"Image", "henge.dtb", "arch.hvsparse.xz"};
    static const uint64_t limits[] = {128ull << 20, 1ull << 20, 4ull << 30};
    int count = boot_only ? 2 : 3;
    int dir = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (dir < 0) return -1;
    zip_t *z = zip_open(archive, ZIP_RDONLY | ZIP_CHECKCONS, NULL);
    zip_stat_t entries[3];
    uint64_t total = 0, done = 0;
    uint8_t *buffer = malloc(CHUNK);
    int rc = -1;
    if (!z || !buffer || zip_get_num_entries(z, 0) != 3) goto out;
    for (int i = 0; i < count; ++i) {
        zip_stat_t *entry = &entries[i];
        if (zip_stat(z, names[i], 0, entry) || !(entry->valid & ZIP_STAT_SIZE) ||
            !entry->size || entry->size > limits[i]) goto out;
        total += entry->size;
    }
    for (int i = 0; i < count; ++i) {
        zip_file_t *file = zip_fopen_index(z, entries[i].index, 0);
        if (!file) goto out;
        int fd = openat(dir, names[i], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        int failed = fd < 0;
        uint64_t left = entries[i].size;
        while (!failed && left) {
            if (progress && progress(done, total)) { failed = 1; break; }
            zip_int64_t n = zip_fread(file, buffer, left < CHUNK ? left : CHUNK);
            if (n <= 0 || write_all(fd, buffer, (size_t)n)) { failed = 1; break; }
            done += (uint64_t)n;
            left -= (uint64_t)n;
        }
        if (!failed && zip_fread(file, buffer, 1) != 0) failed = 1;
        if (zip_fclose(file)) failed = 1;
        if (fd >= 0 && close(fd)) failed = 1;
        if (failed) goto out;
    }
    rc = 0;
out:
    free(buffer);
    if (z) zip_discard(z);
    close(dir);
    return rc;
}
