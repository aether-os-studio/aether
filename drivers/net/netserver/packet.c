#include "netserver.h"
#include <aether/string.h>
#include <stddef.h>

static struct netif *interface_by_index(uint32_t index) {
    struct netif *netif;
    NETIF_FOREACH(netif)
    if (netif_get_index(netif) == index)
        return netif;
    return NULL;
}

static void release_view(struct pbuf *buffer) {
    struct net_packet *packet =
        (void *)((uint8_t *)buffer - offsetof(struct net_packet, view));
    pbuf_free(packet->owner);
}

void net_packet_input(struct net_interface *iface, struct pbuf *packet) {
    struct net_service *service = net_active_service();
    uint8_t header[14];
    if (pbuf_copy_partial(packet, header, sizeof(header), 0) != sizeof(header))
        return;
    uint16_t protocol;
    memcpy(&protocol, header + 12, sizeof(protocol));
    uint32_t index = netif_get_index(&iface->netif);
    for (struct net_socket *socket = service->packet_sockets; socket != NULL;
         socket = socket->packet_next) {
        if (socket->shut_read || socket->ethernet_protocol == 0 ||
            (socket->ethernet_protocol != protocol &&
             socket->ethernet_protocol != lwip_htons(3)) ||
            (socket->interface != 0 && socket->interface != index))
            continue;
        uint16_t offset =
            socket->protocol == AETHER_NET_PACKET_DGRAM ? 14U : 0U;
        struct pbuf view = *packet;
        view.payload = (uint8_t *)packet->payload + offset;
        view.len = (uint16_t)(packet->len - offset);
        view.tot_len = (uint16_t)(packet->tot_len - offset);
        uint32_t accepted = net_filter_run(socket, &view);
        if (accepted == 0 || socket->received_bytes >= NET_RECEIVE_BUDGET)
            continue;
        if (accepted > view.tot_len)
            accepted = view.tot_len;
        if (accepted > NET_RECEIVE_BUDGET - socket->received_bytes)
            continue;
        struct net_packet *received = ucalloc(1, sizeof(*received));
        if (received == NULL)
            continue;
        /* A separate pbuf view keeps the DMA frame alive while lwIP adjusts its
         * own payload/header. */
        received->view.custom_free_function = release_view;
        received->buffer =
            pbuf_alloced_custom(PBUF_RAW, (uint16_t)accepted, PBUF_REF,
                                &received->view, view.payload, view.len);
        if (received->buffer == NULL) {
            ufree(received);
            continue;
        }
        pbuf_ref(packet);
        received->owner = packet;
        received->address.family = 17;
        received->address.port = protocol;
        received->address.scope = index;
        received->address.bytes[0] = 1; /* ARPHRD_ETHER, host order */
        received->address.bytes[2] =
            header[0] == 0xff ? 1U : ((header[0] & 1U) != 0 ? 2U : 0U);
        received->address.bytes[3] = 6;
        memcpy(received->address.bytes + 4, header + 6, 6);
        if (socket->received_tail != NULL)
            socket->received_tail->next = received;
        else
            socket->received_head = received;
        socket->received_tail = received;
        socket->received_bytes += accepted;
        ++socket->received_packets;
        net_socket_changed(service, socket);
    }
}

int net_packet_request(struct net_socket *socket,
                       struct aether_net_control *control, void *bytes,
                       size_t capacity) {
    switch (control->operation) {
    case AETHER_NET_BIND:
        if (control->address.family != 17 ||
            (control->address.scope != 0 &&
             interface_by_index(control->address.scope) == NULL))
            return AETHER_NOT_FOUND;
        socket->interface = control->address.scope;
        socket->ethernet_protocol = control->address.port;
        return AETHER_OK;
    case AETHER_NET_ADDRESS:
        if (control->value != 0)
            return AETHER_POSIX_NOT_CONNECTED;
        memset(&control->address, 0, sizeof(control->address));
        control->address.family = 17;
        control->address.scope = socket->interface;
        control->address.port = socket->ethernet_protocol;
        control->address.bytes[0] = 1;
        control->address.bytes[3] = 6;
        {
            struct netif *netif = interface_by_index(socket->interface);
            if (netif != NULL)
                memcpy(control->address.bytes + 4, netif->hwaddr, 6);
        }
        return AETHER_OK;
    case AETHER_NET_OPTION:
        if (control->value == (263U << 16 | 8U)) {
            socket->auxiliary = control->flags != 0;
            return AETHER_OK;
        }
        return AETHER_NOT_SUPPORTED;
    case AETHER_NET_SEND: {
        const struct aether_net_address *destination = &control->address;
        uint32_t index =
            destination->scope != 0 ? destination->scope : socket->interface;
        struct netif *netif = interface_by_index(index);
        if (netif == NULL || netif->linkoutput == NULL)
            return AETHER_NOT_FOUND;
        if (!netif_is_up(netif))
            return AETHER_POSIX_NETWORK_UNREACHABLE;
        if (control->length > capacity || control->length > netif->mtu + 14U)
            return AETHER_POSIX_MESSAGE_SIZE;
        struct pbuf *payload =
            pbuf_alloc(PBUF_RAW, (uint16_t)control->length, PBUF_REF);
        if (payload == NULL)
            return AETHER_NO_MEMORY;
        payload->payload = bytes;
        struct pbuf *frame = payload;
        if (socket->protocol == AETHER_NET_PACKET_DGRAM) {
            if (destination->family != 17 || destination->bytes[3] != 6 ||
                control->length > netif->mtu) {
                pbuf_free(payload);
                return AETHER_INVALID;
            }
            frame = pbuf_alloc(PBUF_RAW, 14, PBUF_RAM);
            if (frame == NULL) {
                pbuf_free(payload);
                return AETHER_NO_MEMORY;
            }
            uint8_t *header = frame->payload;
            memcpy(header, destination->bytes + 4, 6);
            memcpy(header + 6, netif->hwaddr, 6);
            memcpy(header + 12, &destination->port, 2);
            pbuf_cat(frame, payload);
        }
        err_t error = netif->linkoutput(netif, frame);
        pbuf_free(frame);
        return net_error(error);
    }
    default:
        return AETHER_NOT_SUPPORTED;
    }
}
