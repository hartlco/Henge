#ifndef HENGEVM_VIRTIO_NET_H
#define HENGEVM_VIRTIO_NET_H

#include "virtio.h"

/* virtio-net with one queue pair. The host side of the network is a pair of
   hooks: `transmit` gets every frame the guest sends, and frames for the guest
   go in through hv_virtio_net_receive. No backend is attached yet. */
typedef struct HvVirtioNet {
    HvVirtio vio;
    void (*transmit)(void *opaque, const uint8_t *frame, uint32_t len);
    void *opaque;
    uint64_t tx_frames, rx_frames, rx_dropped;
    uint64_t tx_bytes, rx_bytes; /* Ethernet frames, excluding the virtio header */
    uint64_t rx_buffers;         /* completed receive chains carrying Ethernet data */
    uint64_t tx_checksums, tx_joined; /* sends whose checksum the device finished, and those of many segments */
    uint8_t rx_group[14 + 65535]; /* scratch for one negotiated IPv4 receive offload */
} HvVirtioNet;

/* msix: offer message interrupts (the board needs a doorbell for them). */
HvVirtioNet *hv_virtio_net_create(HvMachine *m, HvPcie *bus, const uint8_t mac[6], int msix);
/* Returns 0 if the guest had no receive buffer posted (the caller keeps the frame for later). */
int hv_virtio_net_receive(HvVirtioNet *n, const uint8_t *frame, uint32_t len);
int hv_virtio_net_receive_batch(HvVirtioNet *n, const uint8_t *const *frames,
                                const uint32_t *lens, int count);
void hv_virtio_net_set_link(HvVirtioNet *n, int up);
/* 1 if the guest's driver notices hv_virtio_net_set_link. */
int hv_virtio_net_hears_link(const HvVirtioNet *n);

#endif
