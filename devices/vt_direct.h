#ifndef HENGEVM_VT_DIRECT_H
#define HENGEVM_VT_DIRECT_H

#include "vt_encoder.h"
#include "vt_host.h"

/* Hardware compression for systems that refuse the paravirtual encoder. The caller
   owns both the returned host and the independently allocated routing table. */
void *vt_direct_create(VtHostSend send, void *ctx, dispatch_queue_t queue, VtEncoders **routes);
/* All calls after creation run on the serial video queue. Only VT_NATIVE messages
   approved by vt_encoders_route are delivered here. */
int vt_direct_deliver(void *host, const uint8_t *b, size_t n, IOSurfaceRef const *surfaces, const uint64_t *ids, int count);
void vt_direct_reset(void *host);
void vt_direct_destroy(void *host);
#endif
