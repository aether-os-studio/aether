#include "netserver.h"
#include <aether/syscall.h>
#include <aether/string.h>

static void answer(struct net_client *client,
                   const struct aether_net_control *control, uint64_t cookie,
                   aether_handle_t capability) {
    client->response = (struct aether_message){
        .cookie = cookie,
        .capability = capability,
        .control_length = sizeof(*control),
        .rights = capability != 0
                      ? AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER |
                            AETHER_RIGHT_WRITE | AETHER_RIGHT_INSPECT
                      : 0};
    memcpy(client->response.control, control, sizeof(*control));
    client->responding = true;
}

void net_client_destroy(struct net_service *service,
                        struct net_client *client) {
    while (client->sockets != NULL)
        net_socket_destroy(service, client->sockets);
    struct net_client **link = &service->clients;
    while (*link != NULL && *link != client)
        link = &(*link)->next;
    if (*link != NULL)
        *link = client->next;
    (void)uhashmap_remove(&service->clients_by_id, client->id);
    uhashmap_destroy(&client->identifiers);
    if (client->session != 0)
        (void)aether_destroy_handle(client->session);
    if (client->reply != 0)
        (void)aether_destroy_handle(client->reply);
    ufree(client);
}

static struct net_client *new_client(struct net_service *service,
                                     const struct aether_completion *completion,
                                     aether_handle_t reply) {
    if (service->next_client == 0 ||
        !uhashmap_reserve(&service->clients_by_id,
                          service->clients_by_id.count + 1))
        return NULL;
    struct net_client *client = ucalloc(1, sizeof(*client));
    if (client == NULL)
        return NULL;
    client->id = service->next_client++;
    int64_t session = aether_channel_create_tagged(service->queue, client->id);
    if (session < 0) {
        ufree(client);
        return NULL;
    }
    client->session = (aether_handle_t)session;
    client->reply = reply;
    client->owner = completion->sender_program;
    client->next = service->clients;
    service->clients = client;
    (void)uhashmap_put(&service->clients_by_id, client->id, client);
    return client;
}

static int interface_info(struct net_service *service, void *bytes,
                          size_t capacity, struct aether_net_control *control) {
    size_t count = 0;
    struct netif *netif;
    NETIF_FOREACH(netif)
    ++count;
    control->length = (uint32_t)(count * sizeof(struct aether_net_interface));
    control->value = (uint32_t)count;
    if (bytes == NULL)
        return AETHER_OK;
    if (capacity < control->length)
        return AETHER_NO_SPACE;
    count = 0;
    NETIF_FOREACH(netif) {
        struct aether_net_interface *out =
            (struct aether_net_interface *)bytes + count++;
        memset(out, 0, sizeof(*out));
        out->index = netif_get_index(netif);
        out->flags = (netif_is_up(netif) ? 1U : 0U) |
                     (netif_is_link_up(netif) ? 2U : 0U);
        out->mtu = netif->mtu;
        memcpy(out->mac, netif->hwaddr,
               netif->hwaddr_len <= 6 ? netif->hwaddr_len : 6);
        out->name[0] = netif->name[0];
        out->name[1] = netif->name[1];
        bool loopback = netif->name[0] == 'l' && netif->name[1] == 'o';
        uint8_t number = netif->num;
        if (number >= 100) {
            out->name[2] = (char)('0' + number / 100U);
            out->name[3] = (char)('0' + number / 10U % 10U);
            out->name[4] = (char)('0' + number % 10U);
        } else if (number >= 10) {
            out->name[2] = (char)('0' + number / 10U);
            out->name[3] = (char)('0' + number % 10U);
        } else if (!loopback)
            out->name[2] = (char)('0' + number);
        for (struct net_interface *iface = service->interfaces; iface != NULL;
             iface = iface->next)
            if (&iface->netif == netif)
                out->device = iface->identity;
        out->address = netif_ip4_addr(netif)->addr;
        out->netmask = netif_ip4_netmask(netif)->addr;
        out->gateway = netif_ip4_gw(netif)->addr;
        for (int index = 0; index < LWIP_IPV6_NUM_ADDRESSES; ++index) {
            if (ip6_addr_isvalid(netif_ip6_addr_state(netif, index))) {
                memcpy(out->address6, netif_ip6_addr(netif, index)->addr, 16);
                break;
            }
        }
    }
    control->length = (uint32_t)(count * sizeof(struct aether_net_interface));
    control->value = (uint32_t)count;
    return AETHER_OK;
}

void net_process_request(struct net_service *service,
                         const struct aether_completion *completion,
                         aether_handle_t capability) {
    struct aether_net_control control;
    if (completion->control_length != sizeof(control) ||
        completion->sender_thread == 0)
        goto release;
    memcpy(&control, completion->control, sizeof(control));
    if (control.version != AETHER_NET_VERSION || control.status != 0 ||
        (control.reserved != 0 && control.operation != AETHER_NET_ROUTING))
        goto release;
    if (completion->tag == 0) {
        if (control.operation != AETHER_NET_HELLO || capability == 0 ||
            completion->flags != AETHER_COMPLETION_CHANNEL ||
            completion->length != 0 || completion->offset != 0)
            goto release;
        struct net_client *client = new_client(service, completion, capability);
        if (client == NULL) {
            control.status = AETHER_NO_MEMORY;
            struct aether_message response = {.cookie = completion->cookie,
                                              .control_length =
                                                  sizeof(control)};
            memcpy(response.control, &control, sizeof(control));
            (void)aether_channel_send(capability, &response);
            goto release;
        }
        answer(client, &control, completion->cookie, client->session);
        return; /* The client owns the received reply capability. */
    }
    struct net_client *client =
        uhashmap_get(&service->clients_by_id, completion->tag);
    if (client == NULL || client->owner != completion->sender_program ||
        client->responding)
        goto release;
    control.status = AETHER_INVALID;
    uintptr_t mapping = 0;
    size_t mapped_size = 0;
    void *bytes = NULL;
    size_t capacity = 0;
    if (capability != 0) {
        if (completion->flags != AETHER_COMPLETION_MEMORY ||
            completion->length > AETHER_NET_TRANSFER_MAX ||
            completion->offset >
                SIZE_MAX - completion->length - service->page_size)
            goto respond;
        uint64_t offset =
            completion->offset & ~((uint64_t)service->page_size - 1U);
        size_t within = (size_t)(completion->offset - offset);
        mapped_size =
            (within + (size_t)completion->length + service->page_size - 1U) &
            ~((size_t)service->page_size - 1U);
        uint32_t protection = control.operation == AETHER_NET_SEND
                                  ? AETHER_PROT_READ
                                  : AETHER_PROT_READ | AETHER_PROT_WRITE;
        int64_t result = AETHER_INVALID;
        bool persistent = false;
        if (service->transfer_mapping != 0 &&
            service->transfer_size == mapped_size) {
            result = aether_remap(0, service->transfer_mapping, capability,
                                  offset, mapped_size, protection);
            if (result == AETHER_OK) {
                mapping = service->transfer_mapping;
                persistent = true;
            }
        }
        if (!persistent) {
            /* A remap can only replace a range of the same size. */
            if (service->transfer_mapping != 0) {
                result = aether_unmap(0, service->transfer_mapping,
                                      service->transfer_size);
                if (result != AETHER_OK) {
                    control.status = (int)result;
                    goto respond;
                }
                service->transfer_mapping = 0;
                service->transfer_size = 0;
            }
            result =
                aether_map_any(0, capability, offset, mapped_size, protection);
            if (result >= 0) {
                mapping = (uintptr_t)result;
                service->transfer_mapping = mapping;
                service->transfer_size = mapped_size;
                persistent = true;
            }
        }
        if (result < 0) {
            control.status = (int)result;
            goto respond;
        }
        bytes = (uint8_t *)mapping + within;
        capacity = (size_t)completion->length;
    } else if (completion->flags != 0 || completion->length != 0 ||
               completion->offset != 0)
        goto respond;
    if (control.operation == AETHER_NET_CREATE) {
        struct net_socket *socket = net_socket_create(
            service, client, control.address.family, control.value);
        if (socket == NULL)
            control.status = AETHER_NO_MEMORY;
        else {
            if (socket->family == 17)
                socket->ethernet_protocol = (uint16_t)control.flags;
            control.socket = socket->id;
            control.status = AETHER_OK;
        }
    } else if (control.operation == AETHER_NET_INTERFACES) {
        control.status = interface_info(service, bytes, capacity, &control);
    } else if (control.operation == AETHER_NET_ROUTING) {
        size_t length = 0;
        control.status = net_route_request(service, bytes, capacity,
                                           control.value, control.flags,
                                           (uint32_t)control.reserved, &length);
        control.length = (uint32_t)length;
        control.reserved = 0;
    } else {
        struct net_socket *socket =
            uhashmap_get(&client->identifiers, control.socket);
        if (socket == NULL)
            control.status = AETHER_BAD_HANDLE;
        else if (control.operation == AETHER_NET_CLOSE) {
            net_socket_destroy(service, socket);
            control.status = AETHER_OK;
        } else
            control.status =
                net_socket_request(service, socket, &control, bytes, capacity);
    }
respond:
    if (mapping != 0 && mapping != service->transfer_mapping)
        (void)aether_unmap(0, mapping, mapped_size);
    answer(client, &control, completion->cookie, 0);
release:
    if (capability != 0)
        (void)aether_destroy_handle(capability);
}

bool net_service_poll(struct net_service *service) {
    bool work = false;
    for (struct net_client *client = service->clients, *next; client != NULL;
         client = next) {
        next = client->next;
        if (aether_channel_status(client->reply) != AETHER_OK) {
            net_client_destroy(service, client);
            work = true;
            continue;
        }
        if (client->responding) {
            int result = aether_channel_send(client->reply, &client->response);
            if (result == AETHER_OK) {
                client->responding = false;
                work = true;
            } else if (result != AETHER_BUSY)
                net_client_destroy(service, client);
        }
    }
    unsigned budget = 64;
    while (service->dirty_head != NULL && budget-- != 0) {
        struct net_socket *socket = service->dirty_head;
        struct aether_net_control event = {
            .version = AETHER_NET_VERSION,
            .operation = AETHER_NET_EVENT,
            .socket = socket->id,
            .flags = net_socket_ready(socket),
            .status = socket->error,
            .value = socket->connected ? 1U : (socket->connecting ? 2U : 0U)};
        struct aether_message message = {.control_length = sizeof(event)};
        memcpy(message.control, &event, sizeof(event));
        int result = aether_channel_send(socket->client->reply, &message);
        if (result == AETHER_BUSY)
            break;
        service->dirty_head = socket->dirty_next;
        if (service->dirty_head != NULL)
            service->dirty_head->dirty_previous = NULL;
        else
            service->dirty_tail = NULL;
        socket->dirty = false;
        socket->dirty_next = socket->dirty_previous = NULL;
        work = true;
    }
    return work;
}
