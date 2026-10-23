#include "netserver.h"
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
    net_device_release_rx(&packet->iface->device, packet->slot);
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
    if (info.rx_retained >= info.rx_capacity * 3U / 4U) {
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
    ++iface->rx_packets;
    iface->rx_bytes += length;
    net_packet_input(iface, packet);
    if (ethernet_input(packet, &iface->netif) != ERR_OK) {
        ++iface->rx_errors;
        pbuf_free(packet);
    }
    return;
rejected:
    ++iface->rx_errors;
    net_device_release_rx(&iface->device, slot);
}

static err_t init_interface(struct netif *netif) {
    struct net_interface *iface = netif->state;
    struct net_device_info info;
    net_device_get_info(&iface->device, &info);
    netif->name[0] = 'e';
    netif->name[1] = 'n';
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

int net_interface_start(struct net_service *service,
                        struct net_interface *iface) {
    ip4_addr_t zero = {0};
    if (netif_add(&iface->netif, &zero, &zero, &zero, iface, init_interface,
                  ethernet_input) == NULL)
        return AETHER_NO_MEMORY;
    net_device_set_rx_callback(&iface->device, input_frame, iface);
    netif_set_ip6_autoconfig_enabled(&iface->netif, 1);
    if (service->standalone_dhcp) {
        netif_create_ip6_linklocal_address(&iface->netif, 1);
        netif_set_up(&iface->netif);
    }
    struct net_device_info info;
    net_device_get_info(&iface->device, &info);
    if (info.link_up)
        netif_set_link_up(&iface->netif);
    if (service->interfaces == NULL)
        netif_set_default(&iface->netif);
    err_t result =
        service->standalone_dhcp ? dhcp_start(&iface->netif) : ERR_OK;
    if (result != ERR_OK) {
        netif_remove(&iface->netif);
        return net_error(result);
    }
    if (service->standalone_dhcp)
        dhcp6_enable_stateless(&iface->netif);
    iface->next = service->interfaces;
    service->interfaces = iface;
    return AETHER_OK;
}

void net_interface_poll(struct net_interface *iface) {
    if (!iface->device.failed && net_device_poll(&iface->device) != AETHER_OK) {
        netif_set_link_down(&iface->netif);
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
