#ifndef HENGEVM_VT_ENCODER_H
#define HENGEVM_VT_ENCODER_H

#include <CoreFoundation/CoreFoundation.h>
#include <stddef.h>
#include <stdint.h>

/* Encoder side of a mixed device. Probe an isolated Apple session before offering any
   encoders to the Mac. Exchange sends one message and returns the next (malloc'd). */
typedef struct VtEncoders VtEncoders;
typedef int (^VtExchange)(const uint8_t *msg, size_t n, uint8_t **reply, size_t *len);
VtEncoders *vt_encoders_probe(VtExchange exchange);
/* Direct sessions have already encoded a test frame for each entry. */
VtEncoders *vt_encoders_local(CFArrayRef list);
void vt_encoders_reset(VtEncoders *e);
void vt_encoders_destroy(VtEncoders *e);

/* Serial video queue only. For a list reply or rewritten create, replaces the caller's
   malloc'd buffer. Everything else stays on Henge's decoder path unless it belongs to
   an encoder we advertised and the Mac opened in this generation. */
enum VtRoute { VT_OWN, VT_NATIVE, VT_REPLY };
enum VtRoute vt_encoders_route(VtEncoders *e, uint8_t **buf, size_t *len);

#endif
