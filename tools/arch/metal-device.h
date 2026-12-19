#ifndef HENGE_METAL_DEVICE_H
#define HENGE_METAL_DEVICE_H

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "metal-wire.h"

/* uio_pdrv_genirq exposes just the display registers and the upload area.
   The first map is one kernel page. No /dev/mem or privileges are needed. */
static volatile uint32_t *hm_open(struct hm_packet **upload) {
    int fd = open("/dev/henge-metal", O_RDWR | O_CLOEXEC);
    if (fd < 0) return NULL;
    long page = sysconf(_SC_PAGESIZE);
    void *reg = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (reg == MAP_FAILED || *(volatile uint32_t *)reg != HM_MAGIC) goto error;
    if (upload) {
        *upload = mmap(NULL, HM_CAPACITY, PROT_READ | PROT_WRITE, MAP_SHARED, fd, page);
        if (*upload == MAP_FAILED) goto error;
    }
    close(fd);
    return reg;
error:
    if (reg != MAP_FAILED) munmap(reg, page);
    close(fd);
    return NULL;
}

#endif
