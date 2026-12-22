#ifndef HENGEVM_GUEST_CLOCK_H
#define HENGEVM_GUEST_CLOCK_H

#include "machine.h"

/* The Mac's date, as its processes read it (guest_clock.c). Nanoseconds since 1970 in *unix_ns; 0 on success, -1 while
   it cannot be told. From any thread, with the machine alive; what it finds is only good for a look. */
int hv_guest_clock_read(HvMachine *m, int64_t *unix_ns);
/* A new machine: forget where the last one kept its date. */
void hv_guest_clock_reset(void);

/* For this many seconds, answer every time request (NTP) the guest sends, whatever server it asks, from the host's
   clock, and the names of Apple's time servers too (dns_proxy.c). 0: stop. Requests to 10.0.2.2 are always answered:
   the guest may still have that address for a server's name. */
void hv_guest_clock_serve(int seconds);
/* Requests answered since the last hv_guest_clock_serve. */
int hv_guest_clock_served(void);
/* A frame the guest sent: 1 if it was a time request this answered through send. */
int hv_guest_clock_take(const uint8_t *frame, uint32_t len, void (*send)(const uint8_t *frame, uint32_t len, int to_guest));

#endif
