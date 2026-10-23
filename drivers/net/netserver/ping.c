#include "netserver.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <lwip/inet_chksum.h>
#include <lwip/ip.h>

static uint64_t identifier_key(uint32_t family, uint16_t identifier) {
    return ((uint64_t)family << 16) | identifier;
}

static int bind_ping(struct net_socket *socket, const ip_addr_t *ip,
                     uint16_t identifier) {
    if (socket->ping_id != 0)
        return AETHER_INVALID;
    struct net_service *service = net_active_service();
    if (identifier == 0) {
        for (uint32_t attempt = 0; attempt < UINT16_MAX; ++attempt) {
            if (++service->next_ping_id == 0)
                ++service->next_ping_id;
            if (uhashmap_get(&service->ping_identifiers,
                             identifier_key(socket->family,
                                            service->next_ping_id)) == NULL) {
                identifier = service->next_ping_id;
                break;
            }
        }
        if (identifier == 0)
            return AETHER_POSIX_ADDRESS_IN_USE;
    }
    uint64_t key = identifier_key(socket->family, identifier);
    if (uhashmap_get(&service->ping_identifiers, key) != NULL)
        return AETHER_POSIX_ADDRESS_IN_USE;
    if (!uhashmap_reserve(&service->ping_identifiers,
                          service->ping_identifiers.count + 1))
        return AETHER_NO_MEMORY;
    err_t error = raw_bind(socket->raw, ip);
    if (error != ERR_OK)
        return net_error(error);
    socket->ping_id = identifier;
    (void)uhashmap_put(&service->ping_identifiers, key, socket);
    return AETHER_OK;
}

static void address_of(const ip_addr_t *ip, uint16_t identifier,
                       struct aether_net_address *address) {
    memset(address, 0, sizeof(*address));
    address->family = IP_IS_V6(ip) ? 10 : 2;
    address->port = lwip_htons(identifier);
    memcpy(address->bytes, &ip->u_addr, IP_IS_V6(ip) ? 16U : 4U);
    if (IP_IS_V6(ip))
        address->scope = ip6_addr_zone(ip_2_ip6(ip));
}

static uint8_t receive_ping(void *context, struct raw_pcb *pcb,
                            struct pbuf *packet, const ip_addr_t *source) {
    struct net_socket *socket = context;
    uint16_t offset = ip_current_header_tot_len();
    uint8_t header[8];
    if (socket->ping_id == 0 || socket->shut_read || offset > packet->len ||
        packet->tot_len - offset < sizeof(header) ||
        pbuf_copy_partial(packet, header, sizeof(header), offset) !=
            sizeof(header))
        return 0;
    bool v6 = socket->family == 10;
    struct pbuf view = *packet;
    view.payload = (uint8_t *)packet->payload + offset;
    view.len = (uint16_t)(packet->len - offset);
    view.tot_len = (uint16_t)(packet->tot_len - offset);
    if ((v6 ? ip6_chksum_pseudo(&view, 58, view.tot_len, ip_2_ip6(source),
                                ip_2_ip6(ip_current_dest_addr()))
            : inet_chksum_pbuf(&view)) != 0)
        return 0;
    struct aether_net_error report = {0};
    ip_addr_t destination = *source;
    bool is_error = header[0] != (v6 ? 129U : 0U);
    if (is_error) {
        if ((!v6 && header[0] != 3 && header[0] != 11 && header[0] != 12) ||
            (v6 && (header[0] < 1 || header[0] > 4)))
            return 0;
        uint8_t quoted[40];
        uint16_t quoted_size = v6 ? 40 : 20;
        if (pbuf_copy_partial(packet, quoted, quoted_size,
                              (uint16_t)(offset + 8U)) != quoted_size ||
            (quoted[0] >> 4) != (v6 ? 6U : 4U))
            return 0;
        if (v6) {
            if (quoted[6] != 58)
                return 0;
            memcpy(&destination.u_addr.ip6.addr, quoted + 24, 16);
        } else {
            if (quoted[9] != 1 || (quoted[0] & 15U) < 5)
                return 0;
            quoted_size = (uint16_t)((quoted[0] & 15U) * 4U);
            memcpy(&destination.u_addr.ip4.addr, quoted + 16, 4);
        }
        uint32_t start = (uint32_t)offset + 8U + quoted_size;
        if (start > UINT16_MAX ||
            pbuf_copy_partial(packet, quoted, 8, (uint16_t)start) != 8 ||
            quoted[0] != (v6 ? 128U : 8U) || quoted[1] != 0)
            return 0;
        uint16_t identifier;
        memcpy(&identifier, quoted + 4, 2);
        if (lwip_ntohs(identifier) != socket->ping_id ||
            (socket->connected && !ip_addr_eq(&destination, &pcb->remote_ip)))
            return 0;
        report.error = 113; /* EHOSTUNREACH */
        if ((!v6 && header[0] == 3 && header[1] == 3) ||
            (v6 && header[0] == 1 && header[1] == 4))
            report.error = 111; /* ECONNREFUSED */
        if ((!v6 && header[0] == 3 && header[1] == 4) ||
            (v6 && header[0] == 2)) {
            report.error = 90; /* EMSGSIZE */
            if (v6) {
                uint32_t mtu;
                memcpy(&mtu, header + 4, 4);
                report.info = lwip_ntohl(mtu);
            } else
                report.info = (uint32_t)header[6] * 256U + header[7];
        }
        report.origin = v6 ? 3 : 2; /* SO_EE_ORIGIN_ICMP6 / ICMP */
        report.type = header[0];
        report.code = header[1];
        report.family = (uint16_t)socket->family;
        memcpy(report.offender, &source->u_addr, v6 ? 16U : 4U);
        if (v6)
            report.scope = ip6_addr_zone(ip_2_ip6(source));
        offset = (uint16_t)start;
        socket->error = report.error == 90 ? AETHER_POSIX_MESSAGE_SIZE
                        : report.error == 111
                            ? AETHER_POSIX_CONNECTION_REFUSED
                            : AETHER_POSIX_NETWORK_UNREACHABLE;
        net_socket_changed(net_active_service(), socket);
        if (!socket->receive_errors) {
            pbuf_free(packet);
            return 1;
        }
    } else {
        uint16_t identifier;
        memcpy(&identifier, header + 4, 2);
        if (header[1] != 0 || lwip_ntohs(identifier) != socket->ping_id ||
            (socket->connected && !ip_addr_eq(source, &pcb->remote_ip)))
            return 0;
    }
    if (offset > packet->len || socket->received_packets >= 512 ||
        packet->tot_len - offset > NET_RECEIVE_BUDGET - socket->received_bytes)
        return 0;
    struct net_packet *received = ucalloc(1, sizeof(*received));
    if (received == NULL)
        return 0;
    uint32_t accepted = socket->filter != NULL && !is_error
                            ? net_filter_run(socket, &view)
                            : view.tot_len;
    if (accepted == 0) {
        ufree(received);
        return 0;
    }
    received->hop_limit =
        v6 ? IP6H_HOPLIM(ip6_current_header()) : IPH_TTL(ip4_current_header());
    if (socket->timestamp)
        received->timestamp = (uint64_t)aether_clock(AETHER_CLOCK_REALTIME);
    (void)pbuf_remove_header(packet, offset);
    if (!is_error && accepted < packet->tot_len)
        pbuf_realloc(packet, (uint16_t)accepted);
    /* Own this reply instead of copying its DMA buffer or keeping a reference
     * to a pbuf whose payload pointer the IP layer will subsequently change. */
    received->buffer = packet;
    received->source = destination;
    received->error = report;
    struct net_packet **head =
        is_error ? &socket->error_head : &socket->received_head;
    struct net_packet **tail =
        is_error ? &socket->error_tail : &socket->received_tail;
    if (*tail != NULL)
        (*tail)->next = received;
    else
        *head = received;
    *tail = received;
    socket->received_bytes += packet->tot_len;
    ++socket->received_packets;
    net_socket_changed(net_active_service(), socket);
    return 1;
}

int net_ping_init(struct net_socket *socket) {
    socket->raw =
        raw_new_ip_type(socket->family == 2 ? IPADDR_TYPE_V4 : IPADDR_TYPE_V6,
                        socket->family == 2 ? 1 : 58);
    if (socket->raw == NULL)
        return AETHER_NO_MEMORY;
    if (socket->family == 10) {
        socket->raw->chksum_reqd = 1;
        socket->raw->chksum_offset = 2;
    }
    raw_recv(socket->raw, receive_ping, socket);
    return AETHER_OK;
}

void net_ping_destroy(struct net_socket *socket) {
    if (socket->raw != NULL)
        raw_remove(socket->raw);
    if (socket->ping_id != 0)
        (void)uhashmap_remove(&net_active_service()->ping_identifiers,
                              identifier_key(socket->family, socket->ping_id));
    while (socket->error_head != NULL) {
        struct net_packet *packet = socket->error_head;
        socket->error_head = packet->next;
        pbuf_free(packet->buffer);
        ufree(packet);
    }
}

int net_ping_request(struct net_socket *socket,
                     struct aether_net_control *control, void *bytes,
                     size_t capacity) {
    ip_addr_t ip = socket->raw->remote_ip;
    if (control->address.family != 0) {
        if (control->address.family != socket->family ||
            control->address.scope > UINT8_MAX)
            return AETHER_INVALID;
        memset(&ip, 0, sizeof(ip));
        IP_SET_TYPE_VAL(ip,
                        socket->family == 2 ? IPADDR_TYPE_V4 : IPADDR_TYPE_V6);
        memcpy(&ip.u_addr, control->address.bytes,
               socket->family == 2 ? 4U : 16U);
        if (socket->family == 10)
            ip6_addr_set_zone(ip_2_ip6(&ip), (uint8_t)control->address.scope);
    }
    switch (control->operation) {
    case AETHER_NET_BIND:
        return bind_ping(socket, &ip, lwip_ntohs(control->address.port));
    case AETHER_NET_CONNECT: {
        if (socket->ping_id == 0) {
            int result = bind_ping(socket, &socket->raw->local_ip, 0);
            if (result != AETHER_OK)
                return result;
        }
        err_t error = raw_connect(socket->raw, &ip);
        /* Router errors have a different source from an echo's destination.
         * Match the quoted destination in our callback instead. */
        raw_clear_flags(socket->raw, RAW_FLAGS_CONNECTED);
        socket->connected = error == ERR_OK;
        net_socket_changed(net_active_service(), socket);
        return net_error(error);
    }
    case AETHER_NET_ADDRESS: {
        if (control->value != 0 && !socket->connected)
            return AETHER_POSIX_NOT_CONNECTED;
        const ip_addr_t *address = control->value != 0 ? &socket->raw->remote_ip
                                                       : &socket->raw->local_ip;
        if (control->value == 0 && socket->connected &&
            ip_addr_isany(address)) {
            struct netif *netif = ip_route(address, &socket->raw->remote_ip);
            if (netif != NULL)
                address = ip_netif_get_local_ip(netif, &socket->raw->remote_ip);
        }
        if (address == NULL)
            return AETHER_POSIX_NETWORK_UNREACHABLE;
        address_of(address, control->value == 0 ? socket->ping_id : 0,
                   &control->address);
        return AETHER_OK;
    }
    case AETHER_NET_SEND: {
        if (socket->shut_write)
            return AETHER_CLOSED;
        if (control->length > capacity || control->length < 8 ||
            (control->address.family == 0 && !socket->connected))
            return AETHER_INVALID;
        if (control->length > (socket->family == 2 ? 65515U : 65535U))
            return AETHER_POSIX_MESSAGE_SIZE;
        const uint8_t *payload = bytes;
        if (payload[0] != (socket->family == 2 ? 8U : 128U) || payload[1] != 0)
            return AETHER_INVALID;
        if (socket->ping_id == 0) {
            int result = bind_ping(socket, &socket->raw->local_ip, 0);
            if (result != AETHER_OK)
                return result;
        }
        struct pbuf *packet = pbuf_alloc(PBUF_IP, 8, PBUF_RAM);
        if (packet == NULL)
            return AETHER_NO_MEMORY;
        memcpy(packet->payload, payload, 8);
        uint8_t *header = packet->payload;
        header[2] = header[3] = 0;
        uint16_t identifier = lwip_htons(socket->ping_id);
        memcpy(header + 4, &identifier, 2);
        if (control->length > 8) {
            struct pbuf *tail = pbuf_alloc(
                PBUF_RAW, (uint16_t)(control->length - 8U), PBUF_REF);
            if (tail == NULL) {
                pbuf_free(packet);
                return AETHER_NO_MEMORY;
            }
            tail->payload = (void *)(payload + 8);
            pbuf_cat(packet, tail);
        }
        if (socket->family == 2) {
            uint16_t checksum = inet_chksum_pbuf(packet);
            memcpy(header + 2, &checksum, 2);
        }
        err_t error = raw_sendto(socket->raw, packet, &ip);
        pbuf_free(packet);
        return net_error(error);
    }
    default:
        return AETHER_NOT_SUPPORTED;
    }
}
