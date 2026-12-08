#ifndef HENGEVM_VT_HOST_H
#define HENGEVM_VT_HOST_H

/* Henge's own host side of Apple's paravirtual VideoToolbox protocol (devices/virtio_vt.c carries the messages).

   iPadOS won't start decoders for the Mac through Apple's host side (builds 189-191), but it gives Henge its own
   hardware decoders. So Henge answers the Mac's VideoToolbox itself: it lists the decoders it has, makes a
   VTDecompressionSession for each of the Mac's sessions from the stream description the Mac sends, and for each
   compressed picture asks the Mac for one of its surfaces, decodes, copies the picture into that surface and tells
   the Mac the picture is out. The guest's driver and VideoToolbox stay as they are.

   The protocol, as Apple's host on a Mac speaks it (recorded in the lab, vtlab/vtdump.py):
   - Every message: a 0x30-byte header {u32 0x30, 'vtpv', type, u32 flags, session UUID, u64 sequence, 8 zero}, then
     entries {u32 size, "para,KEY=TYP", value} (s32, u32, s64 big-endian; pls: a binary plist; fds: an ISO sample
     description; sbf: a serialized sample buffer; uui: 16 bytes; dat). A leading 0x30-byte 'subs' box names up to
     five of the Mac's surfaces. Flags: 1 the Mac asks, 4 the host answers (same sequence), 0 one-way, 2 the host
     asks, 8 the Mac answers that.
   - decs: the decoder list. +dec: a decoder for a session. dset/dcop/dsup: properties. dsta: start, with the stream's
     description; the host first tells the Mac the pixel buffers to make (Dpba). dfrm: one compressed picture; the
     host asks for a surface (Dbuf), and once the picture is in it says so (Demt), then gives the surface back ('rels',
     a bare 16-byte message). dinv/dfin/-dec/-uui: the end of a session. */

#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <stddef.h>
#include <stdint.h>

typedef struct VtHost VtHost;

/* One message for the Mac (malloc'd; the callee frees it). Called on the host's queue. */
typedef void (*VtHostSend)(void *ctx, uint8_t *msg, size_t n);

/* NULL if this system has no VideoToolbox. Everything runs on `queue` (serial). */
VtHost *vt_host_create(VtHostSend send, void *ctx, dispatch_queue_t queue, int log);
/* On the queue: one message from the Mac, with the surfaces its 'subs' box named (made over its memory). Returns the
   transport status (0, or -12902 for a message that doesn't parse). */
int vt_host_deliver(VtHost *h, const uint8_t *msg, size_t n, IOSurfaceRef const *surfaces, const uint64_t *ids, int count);
/* On the queue: the Mac reset the device or a saved Mac came back; every decoder is gone. */
void vt_host_reset(VtHost *h);
void vt_host_destroy(VtHost *h);
/* Codecs it decodes in hardware (fourccs, zero-terminated, at most 7). */
void vt_host_codecs(uint32_t out[8]);

#endif
