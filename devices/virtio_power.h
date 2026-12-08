#ifndef HENGEVM_VIRTIO_POWER_H
#define HENGEVM_VIRTIO_POWER_H

#include <stdint.h>

#include "virtio.h"

/* Apple's virtual battery, as Virtualization.framework gives a Mac guest the host's battery (PCI 106b:1a07; macOS's
   AppleVirtualPlatformPowerSource driver). The Mac then shows this device's battery as its own: in the menu bar and
   Battery settings, and its power policy runs as it does on a laptop's battery.

   The protocol, from the driver (macOS 15.6.1, AppleVirtualPlatform.kext): config byte 0 is the type (0 a battery,
   1 none). The driver puts one 12-byte buffer on queue 0 for the device to fill; each filled buffer is a state:
   {u8 type = 1, f64 charge in percent (0-100, little-endian, unaligned), u8 on external power, u8 charging,
   u8 fully charged}. The driver reads it, puts the buffer back and publishes CurrentCapacity = percent x 100 of
   MaxCapacity 10000, ExternalConnected, IsCharging, FullyCharged, BatteryInstalled and ExternalChargeCapable.
   Until the first state it shows 100%, on battery, fully charged; this device sends plugged in and full until the
   host tells it otherwise.

   A Mac on this battery gets the laptop's Battery Power settings (system sleep 1 min, display sleep 2 min) and warns
   "Your Mac will sleep soon" at a few percent (lab, 0%: still running). It can't sleep in Henge (IOPMrootDomain
   refuses, error 0xe00002e2: no PSCI SYSTEM_SUSPEND), so only its display goes off: pvg_lite.c sees that, the iPad
   shows black, and host/vm.c wakes it on the iPad's next input. */
typedef struct HvVirtioPower {
    HvVirtio vio;
    uint32_t sent;     /* the state (hv_power_set's count) the driver has; 0 = none since it started */
    uint64_t messages; /* states handed over */
} HvVirtioPower;

HvVirtioPower *hv_virtio_power_create(HvMachine *m, HvPcie *bus);
/* Device lock held (the machine tick): a new state for the driver, if it has a buffer for it. */
void hv_virtio_power_poll(HvVirtioPower *p);
/* A saved Mac was loaded: it gets the battery as it is now. */
void hv_virtio_power_restored(HvVirtioPower *p);

/* Any thread, any time, also before a Mac starts: the host's battery. percent 0-100; plugged: on external power. */
void hv_power_set(double percent, int plugged, int charging, int full);
/* Lab: HV_BATTERY="PERCENT[,unplugged|charging|full|plugged]" sets it; HV_BATTERY_FILE=PATH (the same text) is read
   again every few seconds. Returns whether either is set (the device is added on a Mac only then). */
int hv_power_from_env(void);

#endif
