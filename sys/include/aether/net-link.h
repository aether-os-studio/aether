#ifndef AETHER_NET_LINK_H
#define AETHER_NET_LINK_H

#include <aether/ipc.h>

#define AETHER_LINK_VERSION UINT32_C(0x4e4c0001)
#define AETHER_LINK_SERVICE "net/links"
#define AETHER_LINK_CARRIER 1U
#define AETHER_LINK_WIRELESS 2U
#define AETHER_LINK_DEFER_PUBLISH 4U
#define AETHER_LINK_VNET                                                       \
    8U /* supported by the receiver, in the attach reply                       \
        */

#define AETHER_LINK_SHARED 16U       /* shared packet rings, attach request */
#define AETHER_LINK_SHARED_REPLY 32U /* shared packet rings, attach reply */

enum aether_link_op {
    AETHER_LINK_ATTACH = 1, /* provider channel in, per-link channel out */
    AETHER_LINK_RX,         /* received Ethernet frame */
    AETHER_LINK_TX,         /* frame to transmit, completion uses same cookie */
    AETHER_LINK_TX_DONE,
    AETHER_LINK_STATE,
    AETHER_LINK_READY,
    AETHER_LINK_RX_VNET, /* virtio header followed by an Ethernet packet */
    AETHER_LINK_BUFFER,  /* read-only mapping of the sender's ring */
    AETHER_LINK_KICK     /* packets or completions published in the ring */
};

/* PACKET_VNET_HDR layout. Multibyte fields are little-endian. */
struct aether_link_vnet_header {
    uint8_t flags, type;
    uint8_t header_length[2], segment_size[2], checksum_start[2];
    uint8_t checksum_offset[2];
};

#define AETHER_LINK_VNET_NEEDS_CSUM 1U
#define AETHER_LINK_VNET_TCPV4 1U
#define AETHER_LINK_VNET_TCPV6 4U
#define AETHER_LINK_VNET_UDP_L4 5U
#define AETHER_LINK_VNET_ECN 128U

struct aether_link_message {
    uint32_t version, operation;
    int32_t status;
    uint32_t index, mtu, flags;
    union {
        uint8_t mac[6]; /* attach request */
        char name[6];   /* interface assigned by netserver, attach response */
    };
    uint16_t
        receive_pages; /* receive budget in pages in the VNET attach reply */
};

_Static_assert(sizeof(struct aether_link_message) == 32, "link control size");

/* libc returns a write capability to the interface factory, or negative errno.
 * The POSIX service checks CAP_NET_ADMIN before delegating the capability. */
int64_t aether_net_link_endpoint(void);
int aether_link_send(aether_handle_t channel,
                     struct aether_link_message control, uint64_t cookie,
                     aether_handle_t object, uint32_t rights, uint32_t length);
int aether_link_send_frame(aether_handle_t channel, uint32_t operation,
                           uint64_t cookie, const void *bytes, uint32_t length);
int aether_link_decode(const struct aether_completion *c,
                       struct aether_link_message *control);

#endif
