#include "netserver.h"
#include <aether/format.h>
#include <aether/syscall.h>
#include <aether/string.h>
#include <lwip/etharp.h>
#include <lwip/ethip6.h>
#include <lwip/dhcp6.h>
#include <netif/ethernet.h>

static void tx_done(void *context, int result, uint32_t length) {
    struct net_interface *iface = context;
    if (result == AETHER_OK) {
        ++iface->tx_packets;
        iface->tx_bytes_sent += length;
    } else {
        ++iface->tx_errors;
    }
}

static bool fill_packet(void *source, void *destination, uint32_t length) {
    return pbuf_copy_partial(source, destination, (uint16_t)length, 0) ==
           length;
}

err_t net_output_frame(struct netif *netif, struct pbuf *packet) {
    struct net_interface *iface = netif->state;
    struct net_device_info info;
    net_device_get_info(&iface->device, &info);
    if (packet->tot_len > info.max_frame)
        return ERR_IF;
    if (iface->device.failed)
        return ERR_IF;
    int result =
        iface->tx_head == NULL
            ? net_device_transmit_fill(&iface->device, packet->tot_len,
                                       fill_packet, packet, iface, tx_done)
            : AETHER_BUSY;
    if (result == AETHER_OK)
        return ERR_OK;
    if (result != AETHER_BUSY)
        return ERR_IF;
    if (packet->tot_len > NET_TRANSMIT_BUDGET - iface->tx_bytes)
        return ERR_MEM;
    struct net_tx_packet *queued = umalloc(sizeof(*queued));
    if (queued == NULL)
        return ERR_MEM;
    queued->next = NULL;
    /* A PBUF_REF may name an IPC mapping that is reused on the next request.
       Copy only when the driver is congested; owned pbufs can be retained. */
    bool needs_copy = false;
    for (struct pbuf *part = packet; part != NULL; part = part->next)
        if (PBUF_NEEDS_COPY(part))
            needs_copy = true;
    if (needs_copy) {
        queued->buffer = pbuf_clone(PBUF_RAW, PBUF_RAM, packet);
        if (queued->buffer == NULL) {
            ufree(queued);
            return ERR_MEM;
        }
    } else {
        pbuf_ref(packet);
        queued->buffer = packet;
    }
    queued->length = packet->tot_len;
    if (iface->tx_tail != NULL)
        iface->tx_tail->next = queued;
    else
        iface->tx_head = queued;
    iface->tx_tail = queued;
    iface->tx_bytes += queued->length;
    return ERR_OK;
}

static void free_rx(struct pbuf *buffer) {
    struct net_rx_packet *packet = (struct net_rx_packet *)buffer;
    struct net_interface *iface = packet->iface;
    net_device_release_rx(&iface->device, packet->slot);
    /* A removed interface lives until lwIP gives back its last frame. */
    if (iface->retired && iface->device.ops == NULL) {
        struct net_interface **link = &net_active_service()->retired;
        while (*link != NULL && *link != iface)
            link = &(*link)->next;
        if (*link != NULL)
            *link = iface->next;
        ufree(iface->receive);
        ufree(iface);
    }
}

void net_interface_input(struct net_interface *iface, struct pbuf *packet) {
    ++iface->rx_packets;
    iface->rx_bytes += packet->tot_len;
    net_packet_input(iface, packet);
    if (ethernet_input(packet, &iface->netif) != ERR_OK) {
        ++iface->rx_errors;
        pbuf_free(packet);
    }
}

static void input_frame(void *context, const void *bytes, uint32_t length,
                        uint16_t slot) {
    struct net_interface *iface = context;
    struct pbuf *packet = NULL;
    struct net_device_info info;
    net_device_get_info(&iface->device, &info);
    if (length < 14 || length > UINT16_MAX)
        goto rejected;
    /* Keep a quarter of RX descriptors available for ARP and other connections.
     */
    if (slot >= iface->receive_slots ||
        info.rx_retained >= info.rx_capacity * 3U / 4U) {
        packet = pbuf_alloc(PBUF_RAW, (uint16_t)length, PBUF_RAM);
        if (packet == NULL)
            goto rejected;
        if (pbuf_take(packet, bytes, (uint16_t)length) != ERR_OK) {
            pbuf_free(packet);
            goto rejected;
        }
        net_device_release_rx(&iface->device, slot);
    } else {
        struct net_rx_packet *wrapped = &iface->receive[slot];
        wrapped->iface = iface;
        wrapped->slot = slot;
        wrapped->custom.custom_free_function = free_rx;
        packet = pbuf_alloced_custom(PBUF_RAW, (uint16_t)length, PBUF_REF,
                                     &wrapped->custom, (void *)bytes,
                                     (uint16_t)length);
        if (packet == NULL)
            goto rejected;
    }
    net_interface_input(iface, packet);
    return;
rejected:
    ++iface->rx_errors;
    net_device_release_rx(&iface->device, slot);
}

static void announce(struct netif *netif, const char *event) {
    char name[6], line[64];
    net_netif_name(netif, name);
    int length = usnprintf(line, sizeof(line), "net: %s %s", name, event);
    if (length > 0)
        (void)aether_log_print(
            AETHER_LOG_INFO, line,
            (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
}

static err_t init_interface(struct netif *netif) {
    struct net_interface *iface = netif->state;
    struct net_device_info info;
    net_device_get_info(&iface->device, &info);
    netif->name[0] = info.wireless ? 'w' : 'e';
    netif->name[1] = info.wireless ? 'l' : 'n';
    netif->hwaddr_len = 6;
    memcpy(netif->hwaddr, info.mac, sizeof(info.mac));
    netif->mtu = info.mtu;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_IGMP |
                   NETIF_FLAG_MLD6;
    netif->output = etharp_output;
    netif->output_ip6 = ethip6_output;
    netif->linkoutput = net_output_frame;
    netif->hostname = "aether";
    return ERR_OK;
}

void net_interface_set_up(struct netif *netif, bool up) {
    if (up) {
        if (netif_ip6_addr_state(netif, 0) == IP6_ADDR_INVALID)
            netif_create_ip6_linklocal_address(netif, 1);
        netif_set_up(netif);
    } else {
        netif_set_down(netif);
    }
}

int net_interface_start(struct net_service *service,
                        struct net_interface *iface) {
    ip4_addr_t zero = {0};
    if (netif_add(&iface->netif, &zero, &zero, &zero, iface, init_interface,
                  ethernet_input) == NULL)
        return AETHER_NO_MEMORY;
    netif_set_ip6_autoconfig_enabled(&iface->netif, 1);
    if (service->standalone_dhcp) {
        netif_create_ip6_linklocal_address(&iface->netif, 1);
        netif_set_up(&iface->netif);
    }
    struct net_device_info info;
    net_device_get_info(&iface->device, &info);
    if (info.link_up)
        netif_set_link_up(&iface->netif);
    if (service->interfaces == NULL || netif_default == NULL)
        netif_set_default(&iface->netif);
    err_t result =
        service->standalone_dhcp ? dhcp_start(&iface->netif) : ERR_OK;
    if (result != ERR_OK) {
        net_interface_stop(iface);
        return net_error(result);
    }
    if (info.rx_capacity) {
        iface->receive = ucalloc(info.rx_capacity, sizeof(*iface->receive));
        if (!iface->receive) {
            net_interface_stop(iface);
            return AETHER_NO_MEMORY;
        }
        iface->receive_slots = info.rx_capacity;
    }
    net_device_set_rx_callback(&iface->device, input_frame, iface);
    if (service->standalone_dhcp)
        dhcp6_enable_stateless(&iface->netif);
    iface->next = service->interfaces;
    service->interfaces = iface;
    if (iface->source[0] != 0) {
        announce(&iface->netif, "attached");
        net_link_notify(service, &iface->netif, NET_LINK_ADDED);
    }
    return AETHER_OK;
}

void net_interface_poll(struct net_service *service,
                        struct net_interface *iface) {
    if (!iface->device.failed && net_device_poll(&iface->device) != AETHER_OK &&
        iface->source[0] != 0) {
        /* A hotplugged device that fails is gone, or comes back afresh. */
        net_interface_remove(service, iface);
        return;
    }
    while (iface->tx_head != NULL && !iface->device.failed) {
        struct net_tx_packet *packet = iface->tx_head;
        int result = net_device_transmit_fill(
            &iface->device, (uint32_t)packet->length, fill_packet,
            packet->buffer, iface, tx_done);
        if (result == AETHER_BUSY)
            break;
        iface->tx_head = packet->next;
        if (iface->tx_head == NULL)
            iface->tx_tail = NULL;
        iface->tx_bytes -= packet->length;
        if (result != AETHER_OK)
            ++iface->tx_errors;
        pbuf_free(packet->buffer);
        ufree(packet);
    }
    net_device_kick(&iface->device);
    struct net_device_info info;
    net_device_get_info(&iface->device, &info);
    bool up = info.link_up && !iface->device.failed;
    if (up != netif_is_link_up(&iface->netif)) {
        if (up)
            netif_set_link_up(&iface->netif);
        else
            netif_set_link_down(&iface->netif);
        net_link_notify(service, &iface->netif, NET_LINK_CHANGED);
    }
    uint32_t address = netif_ip4_addr(&iface->netif)->addr;
    if (address != iface->announced) {
        iface->announced = address;
        const uint8_t *octets = (const uint8_t *)&address;
        char event[32];
        if (address != 0 &&
            usnprintf(event, sizeof(event), "address %u.%u.%u.%u", octets[0],
                      octets[1], octets[2], octets[3]) > 0)
            announce(&iface->netif, event);
    }
}

void net_interface_stop(struct net_interface *iface) {
    dhcp_stop(&iface->netif);
    dhcp_cleanup(&iface->netif);
    dhcp6_cleanup(&iface->netif);
    netif_remove(&iface->netif);
    net_device_stop(&iface->device);
    while (iface->tx_head != NULL) {
        struct net_tx_packet *packet = iface->tx_head;
        iface->tx_head = packet->next;
        pbuf_free(packet->buffer);
        ufree(packet);
    }
}

void net_interface_remove(struct net_service *service,
                          struct net_interface *iface) {
    struct net_interface **link = &service->interfaces;
    while (*link != NULL && *link != iface)
        link = &(*link)->next;
    if (*link != NULL)
        *link = iface->next;
    announce(&iface->netif, "removed");
    /* The notice names the interface, so it goes before lwIP forgets it. */
    net_link_notify(service, &iface->netif, NET_LINK_REMOVED);
    net_interface_stop(iface);
    if (netif_default == NULL && service->interfaces != NULL)
        netif_set_default(&service->interfaces->netif);
    if (iface->device.ops == NULL) {
        ufree(iface->receive);
        ufree(iface);
        return;
    }
    iface->retired = true;
    iface->next = service->retired;
    service->retired = iface;
}
