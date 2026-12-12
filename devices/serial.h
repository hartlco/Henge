#ifndef HENGEVM_SERIAL_H
#define HENGEVM_SERIAL_H

#include <stdint.h>

/* The serial number a machine reports, made from its ECID: 12 characters in Apple's shape (a
   three-letter factory, then nine) from the alphabet real serials use, which leaves out I and O.
   The same ECID always gives the same string, so a Mac keeps its serial across boots, and two
   ECIDs give unrelated strings, so no two machines share an identity. `out` is 32 bytes, the size
   of the config region's field (devices/cfg.c), and is NUL-terminated at 12. */
void hv_serial_from_ecid(char out[32], uint64_t ecid);

#endif
