#ifndef VIRTIO_NET_H
#define VIRTIO_NET_H

#include <virtio/transport.h>
#include <stdint.h>
#include <stdbool.h>

/* Virtio-net device ID */
#define VIRTIO_NET_DEVICE_ID 1U

/* Feature bits */
#define VIRTIO_NET_F_CSUM (UINT64_C(1) << 0)
#define VIRTIO_NET_F_GUEST_CSUM (UINT64_C(1) << 1)
#define VIRTIO_NET_F_CTRL_GUEST_OFFLOADS (UINT64_C(1) << 2)
#define VIRTIO_NET_F_MTU (UINT64_C(1) << 3)
#define VIRTIO_NET_F_MAC (UINT64_C(1) << 5)
#define VIRTIO_NET_F_GUEST_TSO4 (UINT64_C(1) << 7)
#define VIRTIO_NET_F_GUEST_TSO6 (UINT64_C(1) << 8)
#define VIRTIO_NET_F_GUEST_ECN (UINT64_C(1) << 9)
#define VIRTIO_NET_F_GUEST_UFO (UINT64_C(1) << 10)
#define VIRTIO_NET_F_HOST_TSO4 (UINT64_C(1) << 11)
#define VIRTIO_NET_F_HOST_TSO6 (UINT64_C(1) << 12)
#define VIRTIO_NET_F_HOST_ECN (UINT64_C(1) << 13)
#define VIRTIO_NET_F_HOST_UFO (UINT64_C(1) << 14)
#define VIRTIO_NET_F_MRG_RXBUF (UINT64_C(1) << 15)
#define VIRTIO_NET_F_STATUS (UINT64_C(1) << 16)
#define VIRTIO_NET_F_CTRL_VQ (UINT64_C(1) << 17)
#define VIRTIO_NET_F_CTRL_RX (UINT64_C(1) << 18)
#define VIRTIO_NET_F_CTRL_VLAN (UINT64_C(1) << 19)
#define VIRTIO_NET_F_GUEST_ANNOUNCE (UINT64_C(1) << 21)
#define VIRTIO_NET_F_MQ (UINT64_C(1) << 22)
#define VIRTIO_NET_F_CTRL_MAC_ADDR (UINT64_C(1) << 23)

/* Queue indices */
#define VIRTIO_NET_RXQ 0U
#define VIRTIO_NET_TXQ 1U
#define VIRTIO_NET_CTRLQ 2U

/* Queue sizes */
#define VIRTIO_NET_QUEUE_SIZE 256U
#define VIRTIO_NET_RX_SLOTS 128U
#define VIRTIO_NET_TX_SLOTS 128U

/* Buffer sizes */
#define VIRTIO_NET_HDR_SIZE 12U
#define VIRTIO_NET_BUFFER_SIZE 2048U

/* Status values */
#define VIRTIO_NET_S_LINK_UP 1U
#define VIRTIO_NET_S_ANNOUNCE 2U

/* Packet header flags */
#define VIRTIO_NET_HDR_F_NEEDS_CSUM 1U
#define VIRTIO_NET_HDR_F_DATA_VALID 2U
#define VIRTIO_NET_HDR_F_RSC_INFO 4U

/* GSO types */
#define VIRTIO_NET_HDR_GSO_NONE 0U
#define VIRTIO_NET_HDR_GSO_TCPV4 1U
#define VIRTIO_NET_HDR_GSO_UDP 3U
#define VIRTIO_NET_HDR_GSO_TCPV6 4U
#define VIRTIO_NET_HDR_GSO_ECN 0x80U

struct virtio_net_hdr {
    uint8_t flags;
    uint8_t gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
    uint16_t num_buffers;
} __attribute__((packed));

struct virtio_net_config {
    uint8_t mac[6];
    uint16_t status;
    uint16_t max_virtqueue_pairs;
    uint16_t mtu;
} __attribute__((packed));

/* RX buffer descriptor */
struct virtio_net_rx_buffer {
    bool active;
    bool retained;
    uint16_t descriptor_index;
    uint64_t physical;
    void *data;
    uint32_t length;
};

/* TX buffer descriptor */
struct virtio_net_tx_buffer {
    bool active;
    uint16_t descriptor_index;
    uint64_t physical;
    void *context;
    void (*complete)(void *context, int result, uint32_t length);
    int64_t deadline;
    uint32_t length;
};

typedef void (*virtio_net_rx_callback)(void *context, const void *data,
                                       uint32_t length, uint16_t slot);

struct virtio_net {
    struct virtio_transport transport;
    aether_handle_t dma;
    uintptr_t mapping;
    uint64_t physical;

    /* Device configuration */
    uint8_t mac[6];
    uint16_t mtu;
    uint16_t status;
    uint64_t features;

    /* RX state */
    uint16_t rx_available;
    uint16_t rx_notified;
    uint16_t rx_used;
    uint16_t rx_retained;
    uint64_t rx_free[2];
    struct virtio_net_rx_buffer rx_buffers[VIRTIO_NET_RX_SLOTS];
    virtio_net_rx_callback rx_callback;
    void *rx_context;

    /* TX state */
    uint16_t tx_available;
    uint16_t tx_notified;
    uint16_t tx_used;
    uint64_t tx_free[2];
    struct virtio_net_tx_buffer tx_buffers[VIRTIO_NET_TX_SLOTS];
    /* Timestamp sampled by virtio_net_poll and reused for TX deadlines. */
    int64_t now;

    /* A TX descriptor has been published and still needs a queue kick. */
    bool tx_pending_kick;

    bool failed;
    bool stopped;
};

/* Initialize and start the virtio-net device */
int virtio_net_start(struct virtio_net *net);

/* Submit a packet for transmission */
int virtio_net_transmit(struct virtio_net *net, const void *data,
                        uint32_t length, void *context,
                        void (*complete)(void *context, int result,
                                         uint32_t length));
int virtio_net_transmit_fill(struct virtio_net *net, uint32_t length,
                             bool (*fill)(void *source, void *destination,
                                          uint32_t length),
                             void *source, void *context,
                             void (*complete)(void *, int, uint32_t));

/* Notify the device after one or more TX descriptors have been published. */
void virtio_net_kick(struct virtio_net *net);

/* Poll for completed operations */
int virtio_net_poll(struct virtio_net *net);

/* Set receive callback */
void virtio_net_set_rx_callback(struct virtio_net *net,
                                virtio_net_rx_callback callback, void *context);
/* The callback owns an RX slot until it releases it, including on errors. */
void virtio_net_release_rx(struct virtio_net *net, uint16_t slot);

/* Check if device has outstanding operations */
bool virtio_net_busy(const struct virtio_net *net);

/* Stop and cleanup the device */
void virtio_net_stop(struct virtio_net *net);

#endif
