/* The released Arch images share the board in tools/arch/henge.dts. Locate
   fields by node and property, not by file offsets: the GPU and display
   updates have different structure blocks and string tables. */
#include "vmapple.h"
#include <string.h>

enum { BEGIN_NODE = 1, END_NODE = 2, PROP = 3, NOP = 4, END = 9 };

static uint32_t get32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return __builtin_bswap32(v);
}

static uint64_t get64(const uint8_t *p) {
    return (uint64_t)get32(p) << 32 | get32(p + 4);
}

static void put32(uint8_t *p, uint32_t value) {
    value = __builtin_bswap32(value);
    memcpy(p, &value, sizeof value);
}

static void put64(uint8_t *p, uint64_t value) {
    put32(p, value >> 32);
    put32(p + 4, (uint32_t)value);
}

typedef struct {
    uint8_t *memory, *redistributors, *cpu1, *cpu1_end, *cpu1_id;
} ArchNodes;

/* Walk the bounded FDT v17 structure once. Only the original two-CPU
   layout is editable. In particular, never duplicate a phandle. */
static int locate(uint8_t *p, uint8_t *end, const char *names, size_t names_len, ArchNodes *out) {
    const char *node = "";
    int depth = 0, cpu = -1, seen = 0, root = 0;
    while (end - p >= 4) {
        uint32_t token = get32(p);
        p += 4;
        if (token == BEGIN_NODE) {
            const char *name = (const char *)p;
            const uint8_t *nul = memchr(p, 0, end - p);
            if (!nul) return -1;
            if (!depth) {
                if (root || *name) return -1;
                root = 1;
            }
            depth++;
            if (depth == 2) {
                node = name;
                if ((!strncmp(node, "memory@", 7) && strcmp(node, "memory@70000000")) ||
                    !strcmp(node, "memory")) return -1;
            }
            if (depth >= 3 && !strcmp(node, "cpus")) {
                if (depth != 3 || (strcmp(name, "cpu@0") && strcmp(name, "cpu@1"))) return -1;
                cpu = name[4] - '0';
                if (seen & (1 << cpu)) return -1;
                if (cpu == 1) out->cpu1 = p - 4;
            }
            p += (nul - p + 4) & ~(size_t)3;
        } else if (token == END_NODE) {
            if (!depth) return -1;
            if (depth == 3 && cpu != -1) {
                if (!(seen & (1 << cpu))) return -1;
                if (cpu == 1) out->cpu1_end = p;
                cpu = -1;
            }
            if (depth == 2) node = "";
            depth--;
        } else if (token == PROP) {
            if (!depth || end - p < 8) return -1;
            size_t len = get32(p), off = get32(p + 4);
            p += 8;
            if (len > (size_t)(end - p) || off >= names_len || !memchr(names + off, 0, names_len - off))
                return -1;
            const char *property = names + off;
            if (cpu == 1 && (!strcmp(property, "phandle") || !strcmp(property, "linux,phandle"))) return -1;
            if (!strcmp(property, "reg")) {
                if (cpu != -1) {
                    if (len != 4 || get32(p) != (uint32_t)cpu || (seen & (1 << cpu))) return -1;
                    seen |= 1 << cpu;
                    if (cpu == 1) out->cpu1_id = p;
                } else if (depth == 2 && !strcmp(node, "memory@70000000")) {
                    if (out->memory || len != 16 || get64(p) != VMAPPLE_MEM ||
                        get64(p + 8) != HV_LINUX_HELPER_OFFSET) return -1;
                    out->memory = p;
                } else if (depth == 2 && !strcmp(node, "interrupt-controller@10000000")) {
                    if (out->redistributors || len != 32 || get64(p) != VMAPPLE_GIC_DIST ||
                        get64(p + 8) != 0x10000 || get64(p + 16) != VMAPPLE_GIC_REDIST ||
                        get64(p + 24) != 0x40000) return -1;
                    out->redistributors = p + 24;
                }
            }
            p += (len + 3) & ~(size_t)3;
        } else if (token == END) {
            if (depth || seen != 3 || !out->memory || !out->redistributors || !out->cpu1_end) return -1;
            return out->memory < out->cpu1 ? 0 : -1;
        } else if (token != NOP) return -1;
    }
    return -1;
}

int hv_arch_configure_fdt(uint8_t *blob, size_t length, size_t capacity, uint64_t ram_size, int cpus) {
    if (!blob || length < 40 || length > capacity || capacity > (2u << 20) ||
        get32(blob) != 0xd00dfeed || get32(blob + 4) != length || get32(blob + 20) != 17 ||
        (ram_size & 0xfffff) || !hv_linux_resources_valid(ram_size >> 20, cpus)) return -1;
    size_t structure = get32(blob + 8), strings = get32(blob + 12);
    size_t reservations = get32(blob + 16), names_len = get32(blob + 32), size = get32(blob + 36);
    if (reservations < 40 || (reservations & 7) || reservations + 16 > structure ||
        ((structure | size) & 3) || structure + size > strings || strings + names_len > length) return -1;
    ArchNodes nodes = {0};
    if (locate(blob + structure, blob + structure + size, (const char *)blob + strings, names_len, &nodes))
        return -1;

    /* Replace CPU 1 with zero to three secondary nodes. All lengths
       include the original node, so subtract it before adding copies. */
    size_t stride = nodes.cpu1_end - nodes.cpu1;
    size_t secondaries = (cpus - 1) * stride;
    size_t replacement = secondaries + (ram_size > HV_LINUX_LOW_SIZE ? 16 : 0);
    size_t total = length - stride + replacement;
    if (total > capacity) return -1;

    /* Each GICv3 CPU has a 128 KiB redistributor. Edit from the end of
       the structure so inserting bytes never invalidates a later edit. */
    put64(nodes.redistributors, (uint64_t)cpus << 17);
    memmove(nodes.cpu1 + secondaries, nodes.cpu1_end, blob + length - nodes.cpu1_end);
    for (int i = 2; i < cpus; ++i) {
        uint8_t *copy = nodes.cpu1 + (i - 1) * stride;
        memcpy(copy, nodes.cpu1, stride);
        copy[4 + 4] = '0' + i; /* BEGIN_NODE followed by "cpu@N". */
        put32(copy + (nodes.cpu1_id - nodes.cpu1), i);
    }
    if (ram_size > HV_LINUX_LOW_SIZE) {
        uint8_t *high = nodes.memory + 16;
        memmove(high + 16, high, blob + total - 16 - high);
        put32(nodes.memory - 8, 32); /* reg now contains two address/size pairs */
        put64(high, HV_LINUX_HIGH_MEM);
        put64(high + 8, ram_size - HV_LINUX_LOW_SIZE);
    }
    if (total < length) memset(blob + total, 0, length - total);
    put32(blob + 4, total);
    put32(blob + 12, strings - stride + replacement);
    put32(blob + 36, size - stride + replacement);
    return 0;
}
