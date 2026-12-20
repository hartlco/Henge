/* Text moves only in response to a foreground action on the host. A
   guest cannot initiate a pasteboard read or write, even by raising its
   own completion. The exchange area belongs to this Omarchy boot alone. */
#include "arch_link.h"
#include "../tools/arch/helper-wire.h"
#include <stdlib.h>
#include <string.h>

struct HvArchLink {
    HvGic *gic;
    int irq;
    struct hh_mailbox *mail;
    uint32_t next, sequence, operation, status;
    int ready, result;
    int controls, request;
    int swap_left, chord_swap;
    unsigned held_left;
    char *reply;
};

HvArchLink *hv_arch_link_create(HvGic *gic, int irq, uint8_t *exchange) {
    HvArchLink *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->gic = gic;
    d->irq = irq;
    d->mail = (struct hh_mailbox *)exchange;
    d->controls = HH_SHOWN;
    memcpy(d->mail->timezone, "UTC", 4);
    return d;
}

void hv_arch_link_destroy(HvArchLink *d) {
    if (!d) return;
    free(d->reply);
    free(d);
}

uint64_t hv_arch_link_read(void *opaque, uint64_t offset, unsigned size) {
    HvArchLink *d = opaque;
    if (size != 4 || offset % 4) return 0;
    switch (offset / 4) {
    case HH_VERSION: return HH_MAGIC;
    case HH_SEQUENCE: return d->result ? 0 : d->sequence;
    case HH_OPERATION: return d->operation;
    case HH_STATUS: return d->status;
    case HH_CONTROLS: return d->controls;
    case HH_ALT_SUPER: return d->swap_left ? HH_SWAP_LEFT_ALT_SUPER : HH_KEYS_NORMAL;
    default: return 0;
    }
}

void hv_arch_link_write(void *opaque, uint64_t offset, uint64_t value, unsigned size) {
    HvArchLink *d = opaque;
    if (size != 4) return;
    if (offset == HH_READY * 4) {
        d->ready = value == HH_MAGIC;
        if (!d->ready) d->request = HH_SHOWN;
        return;
    }
    if (offset == HH_CONTROLS * 4) {
        if (d->ready && (value == HH_SHOWN || value == HH_HIDDEN ||
                         (value == HH_PANEL_READY && !d->request))) d->request = (int)value;
        return;
    }
    if (offset == HH_ALT_SUPER * 4) {
        if (d->ready && (value == HH_KEYS_NORMAL || value == HH_SWAP_LEFT_ALT_SUPER))
            d->swap_left = value == HH_SWAP_LEFT_ALT_SUPER;
        return;
    }
    if (!d->sequence || value != d->sequence || d->result) return;
    if (offset == HH_ACK * 4) {
        hv_gicv3_set_irq(d->gic, d->irq, 0);
    } else if (offset == HH_DONE * 4) {
        hv_gicv3_set_irq(d->gic, d->irq, 0);
        const uint32_t result = d->mail->result;
        d->result = -1;
        if (result == HH_NO_TEXT) d->result = -2;
        if (result == HH_TOO_LARGE) d->result = -3;
        if (result != HH_OK) return;
        if (d->operation == HH_RECEIVE) {
            const size_t n = d->mail->bytes;
            if (!n || n > HH_TEXT_MAX) return;
            char *copy = malloc(n + 1);
            if (!copy) return;
            memcpy(copy, d->mail->text, n);
            if (memchr(copy, '\0', n)) { free(copy); return; }
            copy[n] = 0;
            d->reply = copy;
        }
        d->result = 1;
    }
}

int hv_arch_link_controls(HvArchLink *d, int hidden) {
    d->controls = hidden ? HH_HIDDEN : HH_SHOWN;
    int request = d->request;
    d->request = 0;
    return request;
}

/* Keep the same mapping until both physical keys are up. The panel can
   change the preference during a drag or between the two key presses. */
uint8_t hv_arch_link_hid(HvArchLink *d, uint8_t usage, int down) {
    enum { LEFT_ALT = 0xe2, LEFT_SUPER = 0xe3 };
    if (!d || (usage != LEFT_ALT && usage != LEFT_SUPER)) return usage;
    unsigned bit = usage == LEFT_ALT ? 1u : 2u;
    if (!d->held_left) d->chord_swap = d->swap_left;
    if (down) d->held_left |= bit;
    else d->held_left &= ~bit;
    if (!d->chord_swap) return usage;
    return usage == LEFT_ALT ? LEFT_SUPER : LEFT_ALT;
}

void hv_arch_link_status(HvArchLink *d, const char *zone, int percent, int plugged, int thermal, int cpu) {
    if (!d) return;
    if (zone && *zone) strlcpy(d->mail->timezone, zone, sizeof d->mail->timezone);
    uint32_t battery = percent >= 0 && percent <= 100 ? (uint32_t)percent : HH_BATTERY;
    d->status = battery | (plugged ? HH_CHARGING : 0) |
        (((uint32_t)thermal & 7) << HH_THERMAL_SHIFT) | ((uint32_t)cpu << HH_CPU_SHIFT);
}

void hv_arch_link_cancel(HvArchLink *d, uint32_t sequence) {
    if (!d || !sequence || d->sequence != sequence) return;
    hv_gicv3_set_irq(d->gic, d->irq, 0);
    memset(d->mail->text, 0, HH_TEXT_MAX);
    d->mail->bytes = 0;
    d->sequence = d->result = d->operation = 0;
    free(d->reply);
    d->reply = NULL;
}

uint32_t hv_arch_link_begin(HvArchLink *d, const char *text) {
    if (!d || !d->ready) return 0;
    size_t n = text ? strlen(text) : 0;
    if (text && (!n || n > HH_TEXT_MAX)) return 0;
    hv_arch_link_cancel(d, d->sequence);
    if (++d->next == 0) ++d->next;
    d->sequence = d->next;
    d->operation = text ? HH_SEND : HH_RECEIVE;
    d->mail->result = 0;
    if (text) memcpy(d->mail->text, text, n);
    d->mail->bytes = (uint32_t)n;
    hv_gicv3_set_irq(d->gic, d->irq, 1);
    return d->sequence;
}

int hv_arch_link_result(HvArchLink *d, uint32_t sequence, char **text) {
    *text = NULL;
    if (!d || !sequence || d->sequence != sequence) return -1;
    if (!d->result) return 0;
    int result = d->result;
    *text = d->reply;
    d->reply = NULL;
    hv_arch_link_cancel(d, sequence);
    return result;
}
