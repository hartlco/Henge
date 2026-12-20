#ifndef HENGE_HELPER_WIRE_H
#define HENGE_HELPER_WIRE_H

#include <stdint.h>

/* One foreground request at a time. The host rings a level-triggered
   interrupt. The helper acknowledges the sequence, then completes it
   after the Wayland selection transfer. No polling or network service. */
#define HH_MAGIC 0x48480001u
#define HH_TEXT_MAX (1u << 20)
#define HH_CAPACITY (2u << 20)
enum hh_register {
    HH_VERSION, HH_SEQUENCE, HH_OPERATION, HH_READY, HH_STATUS,
    HH_ACK, HH_DONE, HH_CONTROLS, HH_ALT_SUPER
};
/* Read the floating controls' current state, write a request. PANEL_READY
   differs from an explicit hide so an early four-finger tap wins. */
enum hh_controls { HH_SHOWN = 1, HH_HIDDEN, HH_PANEL_READY };
/* A zero read means the host predates this register. Only physical keys
   are exchanged. The on-screen Alt and Super buttons keep their labels. */
enum hh_alt_super { HH_KEYS_NORMAL = 1, HH_SWAP_LEFT_ALT_SUPER };
enum hh_operation { HH_SEND = 1, HH_RECEIVE };
enum hh_result { HH_OK = 1, HH_FAILED, HH_NO_TEXT, HH_TOO_LARGE };
struct hh_mailbox {
    char timezone[128];
    uint32_t bytes, result;
    uint8_t text[HH_TEXT_MAX];
};
_Static_assert(sizeof(struct hh_mailbox) <= HH_CAPACITY, "Helper mailbox size");

/* Status register. 127 means no battery reading. A zero thermal value
   means no reading. CPU is the Henge process in percent of one core. */
#define HH_BATTERY 127u
#define HH_CHARGING 128u
#define HH_THERMAL_SHIFT 8
#define HH_CPU_SHIFT 16
#endif
