#ifndef HENGEVM_VIRTIO_INPUT_H
#define HENGEVM_VIRTIO_INPUT_H

#include <pthread.h>

#include "virtio.h"
#include "scroll_trace.h"

/* virtio-input (device type 18), Linux input event codes, as macOS's
   AppleVirtIOInput drivers expect: it calls a device with relative X/Y a
   mouse, one with absolute X/Y a trackpad, and one with keys but no left
   button a keyboard. Events come from the host UI on any thread
   (hv_virtio_input_send) and reach the guest from the CPU thread
   (hv_virtio_input_poll, from the board's tick). */
/* Keep the Mac's mouse relative-only. Linux accepts both coordinate
   types on one device, ordered with its buttons and wheel. */
enum { HV_VINPUT_KEYBOARD, HV_VINPUT_MOUSE, HV_VINPUT_LINUX_MOUSE };

#define HV_EV_SYN 0
#define HV_EV_KEY 1
#define HV_EV_REL 2
#define HV_EV_ABS 3
#define HV_ABS_X 0
#define HV_ABS_Y 1
#define HV_ABS_MAX 0xfffffu
#define HV_REL_X 0
#define HV_REL_Y 1
#define HV_REL_HWHEEL 6
#define HV_REL_WHEEL 8
#define HV_BTN_LEFT 0x110
#define HV_BTN_RIGHT 0x111
#define HV_BTN_MIDDLE 0x112

#define HV_VINPUT_RING 4096

typedef struct HvInputEvent {
    uint16_t type, code;
    uint32_t value;
} HvInputEvent;

typedef struct HvVirtioInput {
    HvVirtio vio;
    int kind;
    pthread_mutex_t mu;
    HvInputEvent ring[HV_VINPUT_RING];
    uint32_t head, tail; /* under mu */
    uint64_t queued, delivered, dropped;
} HvVirtioInput;

HvVirtioInput *hv_virtio_input_create(HvMachine *m, HvPcie *bus, int kind);
/* Any thread: queue one event (send HV_EV_SYN, 0, 0 after each group). */
void hv_virtio_input_send(HvVirtioInput *d, uint16_t type, uint16_t code, int32_t value);
/* Queue a whole report, including its terminating EV_SYN, before waking the CPU. */
void hv_virtio_input_send_events(HvVirtioInput *d, const HvInputEvent *events, unsigned count);
/* Before restarting a saved Mac, end any buttons held by the previous UI. */
void hv_virtio_input_release_buttons(HvVirtioInput *mouse);
/* At most one unread hardware wheel step per axis while the guest is busy. */
void hv_virtio_input_scroll_step(HvVirtioInput *d, int dx, int dy);
void hv_virtio_input_scroll_traced(HvVirtioInput *d, int dx, int dy, HvWheelTicket ticket);
/* CPU thread: hand queued events to the guest's buffers. */
void hv_virtio_input_poll(HvVirtioInput *d);
/* Any thread, for the log: events queued, handed to the guest and lost to a full ring since the device was made,
   those still waiting, and the event buffers the guest has posted that are not filled yet (none while events
   wait means the guest's driver has stopped taking them). */
void hv_virtio_input_counts(HvVirtioInput *d, uint64_t *queued, uint64_t *delivered, uint64_t *dropped, uint32_t *waiting,
                            uint32_t *buffers);

#endif
