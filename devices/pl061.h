#ifndef HENGEVM_PL061_H
#define HENGEVM_PL061_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "gicv3.h"

/* PL061 GPIO, as vmapple has it: inputs pulled low unless the host drives them. */
typedef struct HvPl061 {
    HvGic *gic;
    int intid;
    uint8_t data, dir, isense, ibe, iev, im, istate, afsel;
    uint8_t input;      /* levels the host drives on input pins */
    uint8_t old_in;     /* last of the fields a snapshot keeps (host/snapshot.c) */
    pthread_mutex_t mu; /* the guest's accesses (CPU threads) against the host's levels (any thread) */
} HvPl061;

/* The power button's pin: macOS (AppleVirtualPlatformButtons on the device tree's pl061-buttons) unmasks only pin 6, rising edge. */
#define HV_PL061_POWER_PIN 6

HvPl061 *hv_pl061_create(HvMachine *m, HvGic *gic, uint64_t pa, int intid);
/* Any thread. */
void hv_pl061_set_input(HvPl061 *g, int pin, int level);
/* How the guest set the pins up (direction, interrupt sense, both edges, event, mask, pending), for logs. */
void hv_pl061_describe(HvPl061 *g, char *out, size_t n);

#endif
