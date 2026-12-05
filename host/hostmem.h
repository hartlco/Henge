#ifndef HENGEVM_HOSTMEM_H
#define HENGEVM_HOSTMEM_H

#include <mach/mach.h>
#include <stdint.h>
#include <string.h>

/* What the host has done to this process's memory, for the logs: page faults, pages read in from files, pages taken
   back out of the compressor, and swap-ins (iPads with M-series chips swap compressed memory to storage). Counters
   are since the process started; the sizes are now. About two microseconds. */
typedef struct HvHostMem {
    uint64_t faults, pageins, decompressions, swapins; /* swapins: bytes */
    uint64_t resident, compressed, footprint; /* bytes */
    /* Bytes: memory tagged graphics in the footprint (Metal buffers and textures, IOSurfaces), and how much of it is
       compressed; anonymous memory in all (resident, whether in the footprint or not). */
    uint64_t graphics, graphics_compressed, internal;
} HvHostMem;

static inline void hv_host_mem(HvHostMem *o) {
    memset(o, 0, sizeof *o);
    task_events_info_data_t e;
    mach_msg_type_number_t n = TASK_EVENTS_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&e, &n) == KERN_SUCCESS)
        o->faults = (uint32_t)e.faults, o->pageins = (uint32_t)e.pageins;
    task_vm_info_data_t v;
    n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&v, &n) != KERN_SUCCESS) return;
    o->resident = v.resident_size, o->compressed = v.compressed, o->footprint = (uint64_t)v.phys_footprint;
    o->internal = v.internal;
    if (n >= TASK_VM_INFO_REV3_COUNT) {
        o->graphics = (uint64_t)v.ledger_tag_graphics_footprint;
        o->graphics_compressed = (uint64_t)v.ledger_tag_graphics_footprint_compressed;
    }
    if (n >= TASK_VM_INFO_REV5_COUNT) o->decompressions = (uint32_t)v.decompressions;
    if (n >= TASK_VM_INFO_REV6_COUNT) o->swapins = (uint64_t)v.ledger_swapins;
}

/* The whole host's memory, for the logs: what is free, the file cache, wired memory, and the compressor (the memory it
   takes and what it holds), with its counters since boot. Bytes and counts. */
typedef struct HvSysMem {
    uint64_t free, file, wired, compressor, compressed;
    uint64_t compressions, decompressions, swapouts, swapins;
} HvSysMem;

static inline int hv_sys_mem(HvSysMem *o) {
    static mach_port_t host;
    memset(o, 0, sizeof *o);
    if (!host) host = mach_host_self();
    vm_statistics64_data_t v;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    if (host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&v, &n) != KERN_SUCCESS) return -1;
    uint64_t page = vm_kernel_page_size;
    o->free = (uint64_t)(v.free_count - v.speculative_count) * page;
    o->file = (uint64_t)v.external_page_count * page;
    o->wired = (uint64_t)v.wire_count * page;
    o->compressor = (uint64_t)v.compressor_page_count * page;
    o->compressed = v.total_uncompressed_pages_in_compressor * page;
    o->compressions = v.compressions, o->decompressions = v.decompressions;
    o->swapouts = v.swapouts, o->swapins = v.swapins;
    return 0;
}

#endif
