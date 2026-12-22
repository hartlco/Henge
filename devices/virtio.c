#include "virtio.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Layout of the one BAR (BAR 4, 16 KB), as QEMU's virtio-pci lays it out. */
#define BAR 4
#define COMMON 0x0000
#define ISR 0x1000
#define DEVICE 0x2000
#define NOTIFY 0x3000
#define NOTIFY_MULT 4
#define MSIX_TABLE 0x3800 /* MSI-X table and pending bits, after the notify area (16 bytes) */
#define MSIX_PBA 0x3c00
#define MSIX_CAP 0x90 /* after the notify capability: that one is 20 bytes, up to 0x84 */
#define NO_VECTOR 0xffff

#define DESC_F_NEXT 1
#define DESC_F_WRITE 2
#define DESC_F_INDIRECT 4

static void add_cap(HvVirtio *v, uint8_t at, uint8_t next, uint8_t type, uint32_t off, uint32_t len) {
    uint8_t *c = v->pci.config + at;
    c[0] = 0x09;                    /* vendor-specific */
    c[1] = next;
    c[2] = type == 2 ? 20 : 16;
    c[3] = type;
    c[4] = BAR;
    memcpy(c + 8, &off, 4);
    memcpy(c + 12, &len, 4);
    if (type == 2) {
        uint32_t mult = NOTIFY_MULT;
        memcpy(c + 16, &mult, 4);
    }
}

static void reset(HvVirtio *v) {
    v->driver_features = 0;
    v->dfsel = v->gfsel = 0;
    v->status = 0;
    v->isr = 0;
    v->qsel = 0;
    for (int i = 0; i < v->nq; i++) v->q[i] = (HvVirtq){.size = HV_VIRTQ_MAX_SIZE};
    v->msix_config = NO_VECTOR;
    for (int i = 0; i < HV_VIRTQ_MAX; i++) v->msix_q[i] = NO_VECTOR;
    hv_pci_set_intx(&v->pci, 0);
}

static uint64_t common_read(HvVirtio *v, uint64_t off) {
    HvVirtq *q = v->qsel < v->nq ? &v->q[v->qsel] : NULL;
    switch (off) {
    case 0x00: return v->dfsel;
    case 0x04: return v->dfsel < 2 ? (uint32_t)(v->features >> (32 * v->dfsel)) : 0;
    case 0x08: return v->gfsel;
    case 0x0c: return v->gfsel < 2 ? (uint32_t)(v->driver_features >> (32 * v->gfsel)) : 0;
    case 0x10: return v->msix_n ? v->msix_config : NO_VECTOR; /* config_msix_vector */
    case 0x12: return v->nq;
    case 0x14: return v->status;
    case 0x15: return v->config_gen;
    case 0x16: return v->qsel;
    case 0x18: return q ? q->size : 0;
    case 0x1a: return v->msix_n && v->qsel < v->nq ? v->msix_q[v->qsel] : NO_VECTOR; /* queue_msix_vector */
    case 0x1c: return q ? q->enabled : 0;
    case 0x1e: return v->qsel;                 /* queue_notify_off = queue index */
    case 0x20: return q ? (uint32_t)q->desc : 0;
    case 0x24: return q ? q->desc >> 32 : 0;
    case 0x28: return q ? (uint32_t)q->avail : 0;
    case 0x2c: return q ? q->avail >> 32 : 0;
    case 0x30: return q ? (uint32_t)q->used : 0;
    case 0x34: return q ? q->used >> 32 : 0;
    default: return 0;
    }
}

static void set64(uint64_t *f, uint64_t off, uint64_t v, unsigned size) {
    if (size == 8) *f = v;
    else if (off & 4) *f = (*f & 0xffffffffull) | v << 32;
    else *f = (*f & ~0xffffffffull) | (uint32_t)v;
}

static void common_write(HvVirtio *v, uint64_t off, uint64_t val, unsigned size) {
    HvVirtq *q = v->qsel < v->nq ? &v->q[v->qsel] : NULL;
    switch (off) {
    case 0x00: v->dfsel = (uint32_t)val; break;
    case 0x08: v->gfsel = (uint32_t)val; break;
    case 0x0c:
        if (v->gfsel < 2) {
            uint64_t mask = 0xffffffffull << (32 * v->gfsel);
            v->driver_features = (v->driver_features & ~mask) | (((uint64_t)(uint32_t)val << (32 * v->gfsel)) & v->features);
        }
        break;
    case 0x14:
        if ((uint8_t)val == 0) {
            reset(v);
            if (v->on_reset) v->on_reset(v);
        } else v->status = (uint8_t)val;
        break;
    case 0x10: if (v->msix_n) v->msix_config = (uint16_t)val < v->msix_n ? (uint16_t)val : NO_VECTOR; break;
    case 0x1a: if (v->msix_n && q) v->msix_q[v->qsel] = (uint16_t)val < v->msix_n ? (uint16_t)val : NO_VECTOR; break;
    case 0x16: v->qsel = (uint16_t)val; break;
    case 0x18:
        if (q && val && val <= HV_VIRTQ_MAX_SIZE && !(val & (val - 1))) q->size = (uint16_t)val;
        else if (q) /* the driver would index its rings by a size we do not use: say so */
            fprintf(stderr, "virtio %04x: queue %u size %llu refused (max %d)\n", v->pci.config[2] | v->pci.config[3] << 8,
                    v->qsel, (unsigned long long)val, HV_VIRTQ_MAX_SIZE);
        if (getenv("HV_VIRTIO_CFG_LOG"))
            fprintf(stderr, "virtio %04x: queue %u size %llu\n", v->pci.config[2] | v->pci.config[3] << 8, v->qsel, (unsigned long long)val);
        break;
    case 0x1c: if (q) q->enabled = val & 1; break;
    case 0x20: case 0x24: if (q) set64(&q->desc, off, val, size); break;
    case 0x28: case 0x2c: if (q) set64(&q->avail, off, val, size); break;
    case 0x30: case 0x34: if (q) set64(&q->used, off, val, size); break;
    default: break;
    }
}

static int msix_on(const HvVirtio *v) { return v->msix_n && (v->pci.config[MSIX_CAP + 3] & 0x80); }

/* Send vector vec, or hold it as pending while it (or the function) is masked. */
static void msix_send(HvVirtio *v, uint16_t vec) {
    if (vec >= v->msix_n) return;
    if ((v->pci.config[MSIX_CAP + 3] & 0x40) || (v->msix_table[vec][3] & 1)) {
        v->msix_pba |= 1u << vec;
        return;
    }
    v->msix_pba &= ~(1u << vec);
    uint64_t addr = v->msix_table[vec][0] | (uint64_t)v->msix_table[vec][1] << 32;
    uint32_t data = v->msix_table[vec][2];
    if (addr) hv_phys_write(v->m, addr, &data, 4);
}

/* After a mask bit changed: send what waited. */
static void msix_unmasked(HvVirtio *v) {
    for (uint16_t i = 0; i < v->msix_n; i++)
        if ((v->msix_pba >> i) & 1) msix_send(v, i);
}

static uint64_t bar_read(HvPciDev *d, int bar, uint64_t off, unsigned size) {
    HvVirtio *v = d->opaque;
    if (bar != BAR) return ~0ull;
    if (off < ISR) return common_read(v, off);
    if (v->msix_n && off >= MSIX_TABLE && off < MSIX_TABLE + 16u * v->msix_n) {
        uint32_t i = (uint32_t)(off - MSIX_TABLE) / 16, w = (uint32_t)(off - MSIX_TABLE) % 16 / 4;
        uint64_t r = v->msix_table[i][w];
        if (size == 8 && w % 2 == 0) r |= (uint64_t)v->msix_table[i][w + 1] << 32;
        return r;
    }
    if (v->msix_n && off >= MSIX_PBA && off < MSIX_PBA + 8) return off == MSIX_PBA ? v->msix_pba : 0;
    if (off < DEVICE) { /* ISR: reading clears it and drops the line */
        uint8_t isr = v->isr;
        v->isr = 0;
        hv_pci_set_intx(&v->pci, 0);
        return isr;
    }
    if (off < NOTIFY) {
        uint64_t r = 0;
        uint32_t o = (uint32_t)(off - DEVICE);
        if (o < v->config_len) memcpy(&r, v->config + o, size > v->config_len - o ? v->config_len - o : size);
        static int cfg_log = -1;
        if (cfg_log < 0) cfg_log = getenv("HV_VIRTIO_CFG_LOG") != NULL;
        if (cfg_log) /* debugging: which device config fields the driver reads */
            fprintf(stderr, "virtio %04x:%04x config read +%u (%u) = %llx\n", v->pci.config[0] | v->pci.config[1] << 8,
                    v->pci.config[2] | v->pci.config[3] << 8, o, size, (unsigned long long)r);
        return r;
    }
    return 0;
}

static void bar_write(HvPciDev *d, int bar, uint64_t off, uint64_t val, unsigned size) {
    HvVirtio *v = d->opaque;
    if (bar != BAR) return;
    if (v->msix_n && off >= MSIX_TABLE && off < MSIX_TABLE + 16u * v->msix_n) {
        uint32_t i = (uint32_t)(off - MSIX_TABLE) / 16, w = (uint32_t)(off - MSIX_TABLE) % 16 / 4;
        v->msix_table[i][w] = (uint32_t)val;
        if (size == 8 && w % 2 == 0) v->msix_table[i][w + 1] = (uint32_t)(val >> 32);
        if (w == 3 || (size == 8 && w == 2)) msix_unmasked(v);
        return;
    }
    if (off >= MSIX_TABLE) return; /* the pending bits are read-only */
    if (off < ISR) {
        common_write(v, off, val, size);
    } else if (off >= DEVICE && off < NOTIFY) {
        if (v->config_write) v->config_write(v, (uint32_t)(off - DEVICE), val, size);
    } else if (off >= NOTIFY) {
        int q = (int)((off - NOTIFY) / NOTIFY_MULT);
        if (q < v->nq && v->q[q].enabled && (v->status & 4) && v->notify) v->notify(v, q); /* DRIVER_OK */
    }
}

void hv_virtio_init(HvVirtio *v, HvMachine *m, int device_id, uint32_t class_code, int nq, uint64_t features) {
    memset(v, 0, sizeof *v);
    v->m = m;
    v->nq = (uint16_t)nq;
    v->features = features | HV_VIRTIO_F_VERSION_1;
    hv_pci_init(&v->pci, 0x1af4, (uint16_t)(0x1040 + device_id), class_code << 8 | 1, 0x1af4, (uint16_t)device_id);
    v->pci.opaque = v;
    v->pci.bar_read = bar_read;
    v->pci.bar_write = bar_write;
    hv_pci_add_bar(&v->pci, BAR, 0x4000, 1);
    v->pci.config[0x06] |= 0x10;                 /* capability list */
    v->pci.config[0x34] = 0x40;
    add_cap(v, 0x40, 0x50, 1, COMMON, 0x38);
    add_cap(v, 0x50, 0x60, 3, ISR, 1);
    add_cap(v, 0x60, 0x70, 4, DEVICE, 0x100);
    add_cap(v, 0x70, 0x00, 2, NOTIFY, NOTIFY_MULT * HV_VIRTQ_MAX);
    reset(v);
}

void hv_virtio_interrupt(HvVirtio *v) {
    v->isr |= 1;
    if (!msix_on(v)) {
        hv_pci_set_intx(&v->pci, 1);
        return;
    }
    /* Which queue has news is not said here: each vector the queues use (a driver looks at its rings). */
    uint32_t sent = 0;
    for (int i = 0; i < v->nq; i++) {
        uint16_t vec = v->msix_q[i];
        if (vec < v->msix_n && !((sent >> vec) & 1)) {
            sent |= 1u << vec;
            msix_send(v, vec);
        }
    }
}

/* As hv_virtio_interrupt, for a device that knows which queue has news: the others' vectors stay quiet. */
void hv_virtio_interrupt_queue(HvVirtio *v, int q) {
    if (!msix_on(v)) {
        hv_virtio_interrupt(v);
        return;
    }
    v->isr |= 1;
    msix_send(v, v->msix_q[q]);
}

int hv_virtio_config_heard(const HvVirtio *v) { return msix_on(v) && v->msix_config < v->msix_n; }

void hv_virtio_config_changed(HvVirtio *v) {
    v->config_gen++;
    v->isr |= 2;
    if (msix_on(v)) msix_send(v, v->msix_config);
    else hv_pci_set_intx(&v->pci, 1);
}

void hv_virtio_enable_msix(HvVirtio *v, int n) {
    if (n < 1) return;
    if (n > HV_VIRTIO_MSIX_MAX) n = HV_VIRTIO_MSIX_MAX;
    v->msix_n = (uint16_t)n;
    v->msix_config = NO_VECTOR;
    for (int i = 0; i < HV_VIRTQ_MAX; i++) v->msix_q[i] = NO_VECTOR;
    for (int i = 0; i < n; i++) v->msix_table[i][3] = 1; /* masked until the driver sets it up */
    uint8_t *c = v->pci.config;
    c[0x71] = MSIX_CAP; /* after the notify capability, the last one */
    c[MSIX_CAP] = 0x11;
    c[MSIX_CAP + 1] = 0;
    c[MSIX_CAP + 2] = (uint8_t)(n - 1); /* table size - 1; enable and function mask in the high byte */
    c[MSIX_CAP + 3] = 0;
    v->pci.wmask[MSIX_CAP + 3] = 0xc0;
    uint32_t table = MSIX_TABLE | BAR, pba = MSIX_PBA | BAR;
    memcpy(c + MSIX_CAP + 4, &table, 4);
    memcpy(c + MSIX_CAP + 8, &pba, 4);
}

int hv_virtio_loaded_msix(HvVirtio *v) {
    if (v->pci.config[0x71] == MSIX_CAP) return 1;
    v->msix_n = 0; /* saved before the device offered it: its driver goes on with the line interrupt */
    v->pci.wmask[MSIX_CAP + 3] = 0;
    return 0;
}

int hv_virtq_pop(HvVirtio *v, int qi, HvVirtqElem *e) {
    HvVirtq *q = &v->q[qi];
    uint16_t *avail = hv_phys_ptr(v->m, q->avail, 4 + 2u * q->size);
    if (!avail) return 0; /* not set up: nothing taken (-1 means an element was taken but is broken) */
    uint16_t idx = __atomic_load_n(&avail[1], __ATOMIC_ACQUIRE);
    if (q->last_avail == idx) return 0;
    /* The guest writes the ring entry (and the descriptors) before the index,
       from another core: the acquire above keeps these reads after it, or a
       stale entry (the driver fills unused ones with 0xffff) comes back. */
    uint16_t head = __atomic_load_n(&avail[2 + q->last_avail % q->size], __ATOMIC_RELAXED);
    if (head >= q->size) {
        /* Not written yet as far as this core can see (the driver keeps unused
           entries at 0xffff). Taking it would complete a request that does not
           exist (the guest panics "Adding invalid index 65535") or lose the
           real one: leave it for the next notify or poll. */
        static int said;
        if (said++ < 10)
            fprintf(stderr, "virtio %04x: avail entry %u not ready (head %u, idx %u); retrying later\n",
                    v->pci.config[2] | v->pci.config[3] << 8, q->last_avail, head, idx);
        return 0;
    }
    q->last_avail++;
    if (q->out[head]) {
        static int said;
        if (said++ < 10)
            fprintf(stderr, "virtio %04x q%d: head %u taken again while still outstanding\n",
                    v->pci.config[2] | v->pci.config[3] << 8, qi, head);
    }
    q->out[head] = 1;
    e->head = head;
    e->nseg = 0;
    uint64_t table = q->desc;
    uint32_t count = q->size;
    uint16_t i = head;
    for (uint32_t steps = 0; steps < HV_VIRTQ_MAX_SEGS; steps++) {
        if (i >= count) return -1;
        uint8_t *d = hv_phys_ptr(v->m, table + 16u * i, 16);
        if (!d) return -1;
        uint64_t addr;
        uint32_t len;
        uint16_t flags, next;
        memcpy(&addr, d, 8);
        memcpy(&len, d + 8, 4);
        memcpy(&flags, d + 12, 2);
        memcpy(&next, d + 14, 2);
        if (flags & DESC_F_INDIRECT) { /* not offered, but harmless to follow */
            table = addr;
            count = len / 16;
            i = 0;
            continue;
        }
        if (e->nseg == HV_VIRTQ_MAX_SEGS) return -1;
        e->seg[e->nseg++] = (HvVirtqSeg){addr, len, (flags & DESC_F_WRITE) != 0};
        if (!(flags & DESC_F_NEXT)) return 1;
        i = next;
    }
    return -1;
}

int hv_virtq_push(HvVirtio *v, int qi, const HvVirtqElem *e, uint32_t written) {
    HvVirtq *q = &v->q[qi];
    if (e->head >= q->size || !q->out[e->head]) {
        /* Not something the driver gave us (or given back already): pushing it
           would corrupt its free list. */
        static int said;
        if (said++ < 10)
            fprintf(stderr, "virtio %04x q%d: completion of head %u that is not outstanding (dropped)\n",
                    v->pci.config[2] | v->pci.config[3] << 8, qi, e->head);
        return 0;
    }
    q->out[e->head] = 0;
    uint8_t *used = hv_phys_ptr(v->m, q->used, 4 + 8u * q->size);
    if (!used) return 0;
    uint16_t idx;
    memcpy(&idx, used + 2, 2);
    uint32_t id = e->head;
    memcpy(used + 4 + 8u * (idx % q->size), &id, 4);
    memcpy(used + 8 + 8u * (idx % q->size), &written, 4);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    idx++;
    memcpy(used + 2, &idx, 2);
    return 1;
}

static uint32_t copy(HvVirtio *v, const HvVirtqElem *e, int writable, uint32_t off, uint8_t *buf, uint32_t len) {
    uint32_t done = 0;
    for (int s = 0; s < e->nseg && done < len; s++) {
        const HvVirtqSeg *g = &e->seg[s];
        if (g->write != writable) continue;
        if (off >= g->len) {
            off -= g->len;
            continue;
        }
        uint32_t n = g->len - off;
        if (n > len - done) n = len - done;
        uint8_t *p = hv_phys_ptr(v->m, g->addr + off, n);
        if (!p) break;
        if (writable) {
            memcpy(p, buf + done, n);
            hv_dma_written(v->m, g->addr + off, n); /* after the copy: what was translated from the page is out of date */
        } else memcpy(buf + done, p, n);
        done += n;
        off = 0;
    }
    return done;
}

uint32_t hv_virtq_read(HvVirtio *v, const HvVirtqElem *e, uint32_t off, void *buf, uint32_t len) {
    return copy(v, e, 0, off, buf, len);
}

uint32_t hv_virtq_write(HvVirtio *v, const HvVirtqElem *e, uint32_t off, const void *buf, uint32_t len) {
    return copy(v, e, 1, off, (uint8_t *)buf, len);
}

uint32_t hv_virtq_writable(const HvVirtqElem *e) {
    uint32_t n = 0;
    for (int s = 0; s < e->nseg; s++)
        if (e->seg[s].write) n += e->seg[s].len;
    return n;
}
