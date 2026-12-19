#include "virtio_input.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EVENTQ 0
#define STATUSQ 1

/* Config space (virtio 1.x, 5.8.4): the driver writes select and subsel,
   then reads size and up to 128 bytes of data from offset 8. */
#define CFG_ID_NAME 0x01
#define CFG_ID_SERIAL 0x02
#define CFG_ID_DEVIDS 0x03
#define CFG_PROP_BITS 0x10
#define CFG_EV_BITS 0x11
#define CFG_ABS_INFO 0x12

static void set_bit(uint8_t *bits, unsigned n) {
    bits[n / 8] |= (uint8_t)(1u << (n % 8));
}

/* Answer a query: fill size and data for the current select/subsel. */
static void answer(HvVirtioInput *d) {
    uint8_t *c = d->vio.config;
    uint8_t select = c[0], subsel = c[1];
    uint8_t *data = c + 8;
    memset(c + 2, 0, 6 + 128);
    uint32_t size = 0;
    int kbd = d->kind == HV_VINPUT_KEYBOARD;
    switch (select) {
    case CFG_ID_NAME: {
        const char *name = kbd ? "HengeVM Keyboard" : "HengeVM Mouse";
        size = (uint32_t)strlen(name);
        memcpy(data, name, size);
        break;
    }
    case CFG_ID_SERIAL:
        data[0] = '0';
        size = 1;
        break;
    case CFG_ID_DEVIDS: { /* bustype BUS_VIRTUAL, vendor, product, version */
        /* AppleVirtIOInputKeyboard always says vendor Apple (0x5ac) and takes the
           product from here; HV_KBD_PRODUCT tries others (experiment). */
        uint16_t prod = (uint16_t)(kbd ? (getenv("HV_KBD_PRODUCT") ? atoi(getenv("HV_KBD_PRODUCT")) : 1) : 2);
        uint16_t ids[4] = {0x06, 0x0627, prod, 1};
        memcpy(data, ids, sizeof ids);
        size = sizeof ids;
        break;
    }
    case CFG_PROP_BITS:
        if (!kbd) {
            data[0] = 1; /* INPUT_PROP_POINTER */
            size = 1;
        }
        break;
    case CFG_EV_BITS:
        if (kbd && subsel == HV_EV_KEY) {
            for (unsigned k = 1; k < 0x100; k++) set_bit(data, k); /* every key, no buttons */
            size = 0x100 / 8;
        } else if (!kbd && subsel == HV_EV_KEY) {
            set_bit(data, HV_BTN_LEFT);
            set_bit(data, HV_BTN_RIGHT);
            set_bit(data, HV_BTN_MIDDLE);
            size = HV_BTN_MIDDLE / 8 + 1;
        } else if (!kbd && subsel == HV_EV_REL) {
            set_bit(data, HV_REL_X);
            set_bit(data, HV_REL_Y);
            set_bit(data, HV_REL_HWHEEL);
            set_bit(data, HV_REL_WHEEL);
            size = 2;
        } else if (d->kind == HV_VINPUT_LINUX_MOUSE && subsel == HV_EV_ABS) {
            set_bit(data, HV_ABS_X);
            set_bit(data, HV_ABS_Y);
            size = 1;
        }
        break;
    case CFG_ABS_INFO:
        if (d->kind == HV_VINPUT_LINUX_MOUSE && (subsel == HV_ABS_X || subsel == HV_ABS_Y)) {
            const uint32_t axis[] = {0, HV_ABS_MAX, 0, 0, 0}; /* min, max, fuzz, flat, res */
            memcpy(data, axis, sizeof axis);
            size = sizeof axis;
        }
        break;
    default:
        break;
    }
    c[2] = (uint8_t)size;
    if (getenv("HV_INPUT_LOG")) /* debugging: what the guest driver asks */
        fprintf(stderr, "virtio-input %s: select %#x subsel %u -> size %u\n", kbd ? "keyboard" : "mouse", select, subsel, size);
}

static void config_write(HvVirtio *v, uint32_t off, uint64_t val, unsigned size) {
    HvVirtioInput *d = v->dev;
    for (unsigned i = 0; i < size && off + i < 2; i++) v->config[off + i] = (uint8_t)(val >> (8 * i));
    answer(d);
}

/* The status queue carries LED changes: hand the buffers straight back. */
static void notify(HvVirtio *v, int q) {
    if (getenv("HV_INPUT_LOG")) fprintf(stderr, "virtio-input %s: notify queue %d\n", ((HvVirtioInput *)v->dev)->kind == HV_VINPUT_KEYBOARD ? "keyboard" : "mouse", q);
    if (q != STATUSQ) return; /* new event buffers: delivered at the next poll */
    static HvVirtqElem e;
    int any = 0;
    while (hv_virtq_pop(v, q, &e) > 0) {
        hv_virtq_push(v, q, &e, 0);
        any = 1;
    }
    if (any) hv_virtio_interrupt(v);
}

void hv_virtio_input_send_events(HvVirtioInput *d, const HvInputEvent *events, unsigned count) {
    if (!d || !count) return;
    pthread_mutex_lock(&d->mu);
    for (unsigned i = 0; i < count; i++) {
        if (d->tail - d->head == HV_VINPUT_RING) {
            d->head++; /* full: lose the oldest */
            d->dropped++;
            if (d->kind == HV_VINPUT_MOUSE && hv_scroll_trace_active())
                hv_scroll_trace_retire(d->head, HV_WHEEL_EVICTED);
        }
        d->ring[d->tail++ % HV_VINPUT_RING] = events[i];
    }
    d->queued += count;
    pthread_mutex_unlock(&d->mu);
    hv_machine_wake(d->vio.m);
}

void hv_virtio_input_send(HvVirtioInput *d, uint16_t type, uint16_t code, int32_t value) {
    HvInputEvent ev = {type, code, (uint32_t)value};
    hv_virtio_input_send_events(d, &ev, 1);
}

void hv_virtio_input_release_buttons(HvVirtioInput *mouse) {
    if (!mouse) return;
    /* Older snapshots have no separate button state. The mouse ring
       retains delivered reports too. Look up the last transition for each
       button while the controller and all producers are stopped. */
    HvInputEvent report[] = {{HV_EV_REL, HV_REL_X, 0}, {HV_EV_REL, HV_REL_Y, 0},
                             {HV_EV_KEY, HV_BTN_LEFT, 0}, {HV_EV_KEY, HV_BTN_MIDDLE, 0}, {HV_EV_SYN, 0, 0}};
    unsigned n = 2;
    for (unsigned j = 2; j <= 3; j++) {
        for (unsigned k = 1; k <= HV_VINPUT_RING; k++) {
            const HvInputEvent *e = &mouse->ring[(mouse->tail - k) % HV_VINPUT_RING];
            if (e->type != HV_EV_KEY || e->code != report[j].code) continue;
            if (e->value) report[n++] = report[j];
            break;
        }
    }
    if (n > 2) {
        report[n++] = (HvInputEvent){HV_EV_SYN, 0, 0};
        hv_virtio_input_send_events(mouse, report, n);
    }
}

void hv_virtio_input_scroll_step(HvVirtioInput *d, int dx, int dy) {
    hv_virtio_input_scroll_traced(d, dx, dy, (HvWheelTicket){0});
}

void hv_virtio_input_scroll_traced(HvVirtioInput *d, int dx, int dy, HvWheelTicket ticket) {
    if (!d || (!dx && !dy)) {
        hv_scroll_trace_submit(ticket, HV_WHEEL_UNAVAILABLE, 0, 0, 0);
        return;
    }
    unsigned axes = !!dx + !!dy;
    pthread_mutex_lock(&d->mu);
    for (uint32_t i = d->head; i != d->tail && (dx || dy); i++) {
        const HvInputEvent *ev = &d->ring[i % HV_VINPUT_RING];
        if (ev->type != HV_EV_REL || !ev->value) continue;
        if (ev->code == HV_REL_HWHEEL) dx = 0;
        if (ev->code == HV_REL_WHEEL) dy = 0;
    }
    unsigned suppressed = axes - !!dx - !!dy;
    if (!dx && !dy) {
        hv_scroll_trace_submit(ticket, HV_WHEEL_DUPLICATE, suppressed, 0, 0);
        pthread_mutex_unlock(&d->mu);
        return;
    }
    /* Include both stationary pointer axes, as for a button or legacy wheel report. */
    HvInputEvent report[5] = {{HV_EV_REL, HV_REL_X, 0}, {HV_EV_REL, HV_REL_Y, 0}};
    unsigned n = 2;
    if (dx) report[n++] = (HvInputEvent){HV_EV_REL, HV_REL_HWHEEL, dx < 0 ? (uint32_t)-1 : 1};
    if (dy) report[n++] = (HvInputEvent){HV_EV_REL, HV_REL_WHEEL, dy < 0 ? (uint32_t)-1 : 1};
    report[n++] = (HvInputEvent){HV_EV_SYN, 0, 0};
    if (HV_VINPUT_RING - (d->tail - d->head) < n) {
        hv_scroll_trace_submit(ticket, HV_WHEEL_FULL, suppressed, 0, 0);
        pthread_mutex_unlock(&d->mu);
        return;
    }
    for (unsigned j = 0; j < n; j++) d->ring[d->tail++ % HV_VINPUT_RING] = report[j];
    d->queued += n;
    hv_scroll_trace_submit(ticket, HV_WHEEL_BUFFERED, suppressed, d->tail, n);
    pthread_mutex_unlock(&d->mu);
    hv_machine_wake(d->vio.m);
}

void hv_virtio_input_poll(HvVirtioInput *d) {
    if (!d) return;
    HvVirtio *v = &d->vio;
    if (!(v->status & 4) || !v->q[EVENTQ].enabled) return; /* DRIVER_OK */
    static HvVirtqElem e;
    int any = 0;
    pthread_mutex_lock(&d->mu);
    while (d->head != d->tail) {
        if (hv_virtq_pop(v, EVENTQ, &e) <= 0) break; /* no buffer posted: keep it for later */
        uint32_t i = d->head++ % HV_VINPUT_RING;
        uint8_t ev[8];
        memcpy(ev, &d->ring[i].type, 2);
        memcpy(ev + 2, &d->ring[i].code, 2);
        memcpy(ev + 4, &d->ring[i].value, 4);
        uint32_t bytes = hv_virtq_write(v, &e, 0, ev, sizeof ev);
        int published = hv_virtq_push(v, EVENTQ, &e, bytes);
        if (d->kind == HV_VINPUT_MOUSE && hv_scroll_trace_active()) {
            if (!published || bytes != sizeof ev) hv_scroll_trace_retire(d->head, HV_WHEEL_BAD_BUFFER);
            else if (d->ring[i].type == HV_EV_SYN) hv_scroll_trace_retire(d->head, HV_WHEEL_DELIVERED);
        }
        d->delivered++;
        any = 1;
    }
    pthread_mutex_unlock(&d->mu);
    if (any) hv_virtio_interrupt(v);
}

void hv_virtio_input_counts(HvVirtioInput *d, uint64_t *queued, uint64_t *delivered, uint64_t *dropped, uint32_t *waiting,
                            uint32_t *buffers) {
    *queued = *delivered = *dropped = 0;
    *waiting = *buffers = 0;
    if (!d) return;
    pthread_mutex_lock(&d->mu);
    *queued = d->queued, *delivered = d->delivered, *dropped = d->dropped;
    *waiting = d->tail - d->head;
    const HvVirtq *q = &d->vio.q[EVENTQ];
    const uint16_t *avail = q->enabled && q->size ? hv_phys_ptr(d->vio.m, q->avail, 4 + 2u * q->size) : NULL;
    if (avail) *buffers = (uint16_t)(__atomic_load_n(&avail[1], __ATOMIC_ACQUIRE) - q->last_avail);
    pthread_mutex_unlock(&d->mu);
}

HvVirtioInput *hv_virtio_input_create(HvMachine *m, HvPcie *bus, int kind) {
    HvVirtioInput *d = calloc(1, sizeof *d);
    HvVirtio *v = &d->vio;
    hv_virtio_init(v, m, 18, 0x098000, 2, 0); /* input device, "other" subclass */
    v->dev = d;
    v->notify = notify;
    v->config_write = config_write;
    v->config_len = 8 + 128;
    d->kind = kind;
    pthread_mutex_init(&d->mu, NULL);
    answer(d);
    hv_pcie_attach(bus, &v->pci);
    return d;
}
