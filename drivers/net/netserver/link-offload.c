#include "netserver.h"
#include <aether/net-link.h>
#include <aether/string.h>
#include <lwip/inet_chksum.h>

enum {
    ethernet_header = 14,
    ipv4_header = 20,
    ipv6_header = 40,
    tcp_header = 20,
    udp_header = 8,
    tcp_protocol = 6,
    udp_protocol = 17
};

static uint16_t le16(const uint8_t *bytes) {
    return (uint16_t)((uint16_t)bytes[1] << 8 | bytes[0]);
}

static uint16_t be16(const uint8_t *bytes) {
    return (uint16_t)((uint16_t)bytes[0] << 8 | bytes[1]);
}

static void put16(uint8_t *bytes, uint16_t value) {
    bytes[0] = (uint8_t)(value >> 8);
    bytes[1] = (uint8_t)value;
}

static uint16_t fold(uint32_t sum) {
    sum = (sum & UINT16_MAX) + (sum >> 16);
    return (uint16_t)((sum & UINT16_MAX) + (sum >> 16));
}

static uint16_t checksum_seed(const uint8_t *ip, bool ipv6, uint8_t protocol) {
    const uint8_t *address = ip + (ipv6 ? 8 : 12);
    size_t span = ipv6 ? 32 : 8;
    uint32_t sum = protocol;
    for (size_t i = 0; i < span; i += 2)
        sum += be16(address + i);
    return fold(sum);
}

static size_t transport_offset(const uint8_t *ip, size_t size, bool ipv6,
                               uint8_t protocol, bool *routing) {
    if (!ipv6) {
        if (size < ipv4_header || (ip[0] >> 4) != 4 || ip[9] != protocol ||
            (be16(ip + 6) & 0x3fffU))
            return 0;
        size_t offset = (ip[0] & 15U) * 4U;
        return offset >= ipv4_header && offset <= size ? offset : 0;
    }
    if (size < ipv6_header || (ip[0] >> 4) != 6)
        return 0;
    size_t offset = ipv6_header;
    uint8_t next = ip[6];
    while (next == 0 || next == 43 || next == 60) {
        if (size - offset < 8)
            return 0;
        if (next == 43 && ip[offset + 3])
            *routing = true;
        size_t extension = ((size_t)ip[offset + 1] + 1) * 8;
        if (extension > size - offset)
            return 0;
        next = ip[offset];
        offset += extension;
    }
    return next == protocol ? offset : 0;
}

bool net_link_receive_vnet(struct net_interface *iface, uint8_t *packet,
                           size_t length, uint32_t max_frame) {
    const struct aether_link_vnet_header *vnet = (const void *)packet;
    if (length < sizeof(*vnet) + ethernet_header)
        return false;
    uint8_t *bytes = packet + sizeof(*vnet);
    length -= sizeof(*vnet);
    bool partial = (vnet->flags & AETHER_LINK_VNET_NEEDS_CSUM) != 0;
    size_t start = le16(vnet->checksum_start);
    size_t checksum = le16(vnet->checksum_offset);
    if (!vnet->type) {
        if (length > max_frame || length > UINT16_MAX)
            return false;
        if (partial) {
            if (start + checksum + 2 > length)
                return false;
            uint16_t sum =
                inet_chksum(bytes + start, (uint16_t)(length - start));
            sum = sum ? sum : UINT16_MAX;
            memcpy(bytes + start + checksum, &sum, sizeof(sum));
        }
        struct pbuf *frame = pbuf_alloc(PBUF_RAW, (uint16_t)length, PBUF_RAM);
        if (!frame)
            return false;
        memcpy(frame->payload, bytes, length);
        net_interface_input(iface, frame);
        return true;
    }

    uint8_t type = vnet->type & ~AETHER_LINK_VNET_ECN;
    bool tcp = type == AETHER_LINK_VNET_TCPV4 || type == AETHER_LINK_VNET_TCPV6;
    if (!tcp && type != AETHER_LINK_VNET_UDP_L4)
        return false;
    size_t l2 = ethernet_header;
    uint16_t ether_type = be16(bytes + 12);
    while (ether_type == 0x8100 || ether_type == 0x88a8) {
        if (length - l2 < 4)
            return false;
        ether_type = be16(bytes + l2 + 2);
        l2 += 4;
    }
    bool ipv6 = ether_type == 0x86dd;
    if ((!ipv6 && ether_type != 0x0800) ||
        (tcp && ipv6 != (type == AETHER_LINK_VNET_TCPV6)))
        return false;
    const uint8_t *ip = bytes + l2;
    uint8_t protocol = tcp ? tcp_protocol : udp_protocol;
    bool routing = false;
    size_t ip_header =
        transport_offset(ip, length - l2, ipv6, protocol, &routing);
    size_t l4 = l2 + ip_header;
    if (!ip_header || length - l4 < (tcp ? tcp_header : udp_header))
        return false;
    const uint8_t *transport = bytes + l4;
    size_t transport_header = tcp ? (transport[12] >> 4) * 4U : udp_header;
    if (tcp && (transport_header < tcp_header || (transport[13] & 0x20U)))
        return false;
    size_t header = l4 + transport_header;
    size_t segment = le16(vnet->segment_size);
    if (header >= length || header >= max_frame || !segment ||
        segment > max_frame - header || header + segment > UINT16_MAX)
        return false;

    size_t field = tcp ? 16 : 6;
    if (partial && (start != l4 || checksum != field))
        return false;
    if (!partial && routing)
        return false;
    bool zero_udp = !tcp && !ipv6 && !partial && !be16(transport + field);
    uint32_t original_length = (uint32_t)(length - l4);
    /* The partial checksum already includes the pseudo header. Remove its
     * aggregate length so each segment can supply its own length below. */
    uint16_t seed = partial ? fold((uint32_t)be16(transport + field) +
                                   (uint16_t)~(original_length >> 16) +
                                   (uint16_t)~original_length)
                            : checksum_seed(ip, ipv6, protocol);
    uint32_t sequence =
        tcp ? ((uint32_t)be16(transport + 4) << 16) | be16(transport + 6) : 0;
    uint16_t id = ipv6 ? 0 : be16(ip + 4);
    size_t payload = length - header;
    for (size_t offset = 0; offset < payload; offset += segment) {
        size_t bytes_left = payload - offset;
        size_t part = bytes_left < segment ? bytes_left : segment;
        uint16_t frame_length = (uint16_t)(header + part);
        struct pbuf *segment_buffer =
            pbuf_alloc(PBUF_RAW, frame_length, PBUF_RAM);
        if (!segment_buffer)
            return false;
        uint8_t *frame = segment_buffer->payload;
        uint16_t l4_length = (uint16_t)(frame_length - l4);
        memcpy(frame, bytes, header);
        memcpy(frame + header, bytes + header + offset, part);
        uint8_t *out_ip = frame + l2;
        uint8_t *out_transport = frame + l4;
        if (ipv6) {
            put16(out_ip + 4, (uint16_t)(frame_length - l2 - ipv6_header));
        } else {
            put16(out_ip + 2, (uint16_t)(frame_length - l2));
            put16(out_ip + 4, id++);
            put16(out_ip + 10, 0);
            uint16_t sum = inet_chksum(out_ip, (uint16_t)ip_header);
            memcpy(out_ip + 10, &sum, sizeof(sum));
        }
        if (tcp) {
            uint32_t seq = sequence + (uint32_t)offset;
            put16(out_transport + 4, (uint16_t)(seq >> 16));
            put16(out_transport + 6, (uint16_t)seq);
            if (part < bytes_left)
                out_transport[13] &= (uint8_t)~0x09U; /* FIN and PSH */
            if (offset)
                out_transport[13] &= (uint8_t)~0x80U; /* CWR */
        } else {
            put16(out_transport + 4, l4_length);
        }
        if (!zero_udp) {
            put16(out_transport + field, fold((uint32_t)seed + l4_length));
            uint16_t sum = inet_chksum(out_transport, l4_length);
            if (!tcp && !sum)
                sum = UINT16_MAX;
            memcpy(out_transport + field, &sum, sizeof(sum));
        }
        net_interface_input(iface, segment_buffer);
    }
    return true;
}
