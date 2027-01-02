#include "netserver.h"
#include "wifi.h"
#include <aether/wireless.h>
#include <aether/syscall.h>
#include <aether/string.h>
#include <lwip/dns.h>

#define NET_WIFI_MULTICAST_LIMIT 64U
#define NET_RESOLVE_TIMEOUT_NS UINT64_C(5000000000)

struct dns_lookup {
    bool complete;
    ip_addr_t address;
};

static void dns_lookup_complete(const char *name, const ip_addr_t *address,
                                void *context) {
    (void)name;
    struct dns_lookup *lookup = context;
    if (address)
        ip_addr_copy(lookup->address, *address);
    lookup->complete = true;
}

static int resolve_address(struct net_service *service, const char *name,
                           uint32_t family, uint64_t deadline,
                           struct aether_net_address *result) {
    struct dns_lookup lookup = {0};
    u8_t address_type =
        family == 2 ? LWIP_DNS_ADDRTYPE_IPV4 : LWIP_DNS_ADDRTYPE_IPV6;
    err_t status = dns_gethostbyname_addrtype(
        name, &lookup.address, dns_lookup_complete, &lookup, address_type);
    if (status == ERR_INPROGRESS) {
        while (!lookup.complete) {
            for (struct net_interface *iface = service->interfaces, *next;
                 iface != NULL; iface = next) {
                next = iface->next;
                net_interface_poll(service, iface);
            }
            sys_check_timeouts();
            netif_poll_all();
            (void)aether_yield();
            if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
                return AETHER_TIMED_OUT;
        }
        status = lookup.address.type == IPADDR_TYPE_V4 ||
                         lookup.address.type == IPADDR_TYPE_V6
                     ? ERR_OK
                     : ERR_VAL;
    }
    if (status != ERR_OK)
        return status == ERR_MEM ? AETHER_NO_MEMORY : AETHER_NOT_FOUND;
    memset(result, 0, sizeof(*result));
    if (IP_IS_V4_VAL(lookup.address)) {
        result->family = 2;
        memcpy(result->bytes, ip_2_ip4(&lookup.address), sizeof(ip4_addr_t));
    } else {
        result->family = 10;
        memcpy(result->bytes, ip_2_ip6(&lookup.address), sizeof(ip6_addr_t));
    }
    return AETHER_OK;
}

static int resolve_name(struct net_service *service, const char *name,
                        size_t length, uint32_t family,
                        struct aether_net_address *results, size_t capacity,
                        size_t *count) {
    if (length < 2 || name[length - 1] != '\0' || length > 256 ||
        strnlen(name, length) != length - 1 || capacity == 0 ||
        (family != 0 && family != 2 && family != 10))
        return AETHER_INVALID;
    char *query = umalloc(length);
    if (!query)
        return AETHER_NO_MEMORY;
    memcpy(query, name, length);
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + NET_RESOLVE_TIMEOUT_NS;
    int last_status = AETHER_NOT_FOUND;
    const uint32_t families[] = {2, 10};
    for (size_t index = 0; index < sizeof(families) / sizeof(families[0]);
         ++index) {
        if (family && family != families[index])
            continue;
        if (*count == capacity)
            break;
        int status = resolve_address(service, query, families[index], deadline,
                                     &results[*count]);
        if (status == AETHER_OK)
            ++*count;
        else if (status == AETHER_TIMED_OUT || status == AETHER_NO_MEMORY)
            last_status = status;
    }
    ufree(query);
    return *count ? AETHER_OK : last_status;
}

struct dns_packet_wait {
    const ip_addr_t *server;
    unsigned char *output;
    size_t capacity, length;
    uint16_t identifier;
    int status;
    bool complete;
};

static void dns_packet_received(void *context, struct udp_pcb *pcb,
                                struct pbuf *packet, const ip_addr_t *source,
                                u16_t port) {
    (void)pcb;
    struct dns_packet_wait *wait = context;
    if (port != 53 || !ip_addr_eq(source, wait->server) ||
        packet->tot_len < 12) {
        pbuf_free(packet);
        return;
    }
    unsigned char identifier[2];
    if (pbuf_copy_partial(packet, identifier, sizeof(identifier), 0) !=
            sizeof(identifier) ||
        ((uint16_t)identifier[0] << 8 | identifier[1]) != wait->identifier) {
        pbuf_free(packet);
        return;
    }
    wait->length = packet->tot_len;
    if (wait->length > wait->capacity) {
        wait->status = AETHER_NO_SPACE;
    } else if (pbuf_copy_partial(packet, wait->output, (u16_t)wait->length,
                                 0) != wait->length) {
        wait->status = AETHER_FAULT;
    } else {
        wait->status = AETHER_OK;
    }
    wait->complete = true;
    pbuf_free(packet);
}

static int dns_query_packet(struct net_service *service, const void *query,
                            size_t query_length, void *answer,
                            size_t answer_capacity, size_t *answer_length) {
    const unsigned char *bytes = query;
    if (query_length < 12 || query_length > UINT16_MAX || !answer_capacity ||
        (bytes[2] & 0x80U) != 0 || bytes[4] != 0 || bytes[5] != 1)
        return AETHER_INVALID;
    const ip_addr_t *server = dns_getserver(0);
    if (!server || ip_addr_isany(server))
        return AETHER_NOT_FOUND;
    struct udp_pcb *pcb = udp_new_ip_type(IPADDR_TYPE_ANY);
    if (!pcb)
        return AETHER_NO_MEMORY;
    int status = net_error(udp_bind(pcb, IP_ANY_TYPE, 0));
    struct dns_packet_wait wait = {
        .server = server,
        .output = answer,
        .capacity = answer_capacity,
        .identifier = (uint16_t)(((const unsigned char *)query)[0] << 8 |
                                 ((const unsigned char *)query)[1]),
        .status = AETHER_TIMED_OUT};
    struct pbuf *packet = NULL;
    if (status == AETHER_OK) {
        udp_recv(pcb, dns_packet_received, &wait);
        packet = pbuf_alloc(PBUF_TRANSPORT, (u16_t)query_length, PBUF_RAM);
        if (!packet)
            status = AETHER_NO_MEMORY;
        else if (pbuf_take(packet, query, (u16_t)query_length) != ERR_OK)
            status = AETHER_NO_MEMORY;
        else
            status = net_error(udp_sendto(pcb, packet, server, 53));
    }
    if (packet)
        pbuf_free(packet);
    if (status == AETHER_OK) {
        uint64_t deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                            NET_RESOLVE_TIMEOUT_NS;
        while (!wait.complete) {
            for (struct net_interface *iface = service->interfaces, *next;
                 iface != NULL; iface = next) {
                next = iface->next;
                net_interface_poll(service, iface);
            }
            sys_check_timeouts();
            netif_poll_all();
            (void)aether_yield();
            if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
                break;
        }
        status = wait.status;
    }
    udp_remove(pcb);
    if (status == AETHER_OK)
        *answer_length = wait.length;
    return status;
}

static int queue_response(struct net_client *client,
                          const struct aether_message *message, bool owned,
                          bool multicast) {
    if (client->response_head == NULL) {
        int result = aether_channel_send(client->reply, message);
        if (result != AETHER_BUSY) {
            if (owned)
                (void)aether_destroy_handle(message->capability);
            return result;
        }
    }
    struct net_response *response = umalloc(sizeof(*response));
    if (response == NULL) {
        if (owned)
            (void)aether_destroy_handle(message->capability);
        return AETHER_NO_MEMORY;
    }
    *response = (struct net_response){
        .message = *message, .owned = owned, .multicast = multicast};
    if (client->response_tail != NULL)
        client->response_tail->next = response;
    else
        client->response_head = response;
    client->response_tail = response;
    if (multicast)
        ++client->pending_multicast;
    return AETHER_OK;
}

static void deliver(struct net_service *service, struct net_client *client,
                    const struct aether_message *message, bool owned) {
    if (queue_response(client, message, owned, false))
        net_client_destroy(service, client);
}

int net_wifi_event(struct net_service *service, uint32_t operation,
                   uint64_t token, uint32_t value, uint32_t flags,
                   const void *bytes, size_t length) {
    struct net_client *client = service->wireless_client;
    if (!client)
        return AETHER_CLOSED;
    /* A stalled compatibility client can miss multicast notifications.
     * Leave room for command replies and link updates. */
    bool multicast = operation == AETHER_NET_WIFI_EVENT && value != 0;
    if (multicast && client->pending_multicast >= NET_WIFI_MULTICAST_LIMIT)
        return AETHER_BUSY;
    struct aether_net_control control = {.version = AETHER_NET_VERSION,
                                         .operation = operation,
                                         .socket = token,
                                         .value = value,
                                         .flags = flags,
                                         .length = (uint32_t)length};
    struct aether_message message = {.control_length = sizeof(control)};
    if (length) {
        int64_t memory =
            aether_memory_create(length, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0)
            return (int)memory;
        message.capability = (aether_handle_t)memory;
        message.length = length;
        message.rights = AETHER_RIGHT_READ;
        int result = aether_memory_write(message.capability, 0, bytes, length);
        if (result != AETHER_OK) {
            (void)aether_destroy_handle(message.capability);
            return result;
        }
    }
    memcpy(message.control, &control, sizeof(control));
    return queue_response(client, &message, length != 0, multicast);
}

static void answer(struct net_service *service, struct net_client *client,
                   const struct aether_net_control *control, uint64_t cookie,
                   aether_handle_t capability) {
    struct aether_message message = {
        .cookie = cookie,
        .capability = capability,
        .control_length = sizeof(*control),
        .rights = !capability ? 0
                  : control->operation == AETHER_NET_WIFI_REGISTER
                      ? AETHER_RIGHT_WRITE | AETHER_RIGHT_TRANSFER
                      : AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER |
                            AETHER_RIGHT_WRITE | AETHER_RIGHT_INSPECT};
    memcpy(message.control, control, sizeof(*control));
    deliver(service, client, &message,
            capability && control->operation == AETHER_NET_WIFI_REGISTER);
}

/* Every client hears of interfaces coming and going: an event for socket 0
 * carries the rtnetlink message in a memory capability. */
void net_link_notify(struct net_service *service, struct netif *netif,
                     enum net_link_event kind) {
    if (!net_interface_visible(netif))
        return;
    uint8_t bytes[512];
    size_t length = service->clients != NULL
                        ? net_link_message(netif, kind, bytes, sizeof(bytes))
                        : 0;
    if (length == 0)
        return;
    for (struct net_client *client = service->clients, *next; client != NULL;
         client = next) {
        next = client->next;
        int64_t memory = aether_memory_create(
            service->page_size, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0)
            continue;
        if (aether_memory_write((aether_handle_t)memory, 0, bytes, length) !=
            AETHER_OK) {
            (void)aether_destroy_handle((aether_handle_t)memory);
            continue;
        }
        struct aether_net_control event = {.version = AETHER_NET_VERSION,
                                           .operation = AETHER_NET_EVENT,
                                           .length = (uint32_t)length};
        struct aether_message message = {.capability = (aether_handle_t)memory,
                                         .length = length,
                                         .rights = AETHER_RIGHT_READ,
                                         .control_length = sizeof(event)};
        memcpy(message.control, &event, sizeof(event));
        deliver(service, client, &message, true);
    }
}

void net_client_destroy(struct net_service *service,
                        struct net_client *client) {
    if (client->window) {
        (void)aether_unmap(0, client->window_mapping, client->window_size);
        (void)aether_destroy_handle(client->window);
    }
    if (service->transfer_owner == client) {
        (void)aether_unmap(0, service->transfer_mapping,
                           service->transfer_size);
        service->transfer_owner = NULL;
        service->transfer_mapping = 0;
        service->transfer_size = 0;
    }
    ufree(client->transfer_bytes);
    if (service->wireless_client == client) {
        service->wireless_client = NULL;
        net_wifi_reset();
    }
    while (client->response_head != NULL) {
        struct net_response *response = client->response_head;
        client->response_head = response->next;
        if (response->owned)
            (void)aether_destroy_handle(response->message.capability);
        ufree(response);
    }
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
        service->next_client >= NET_CONTROL_FACTORY_TAG ||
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
    if (net_interface_visible(netif))
        ++count;
    control->length = (uint32_t)(count * sizeof(struct aether_net_interface));
    control->value = (uint32_t)count;
    if (bytes == NULL)
        return AETHER_OK;
    if (capacity < control->length)
        return AETHER_NO_SPACE;
    count = 0;
    NETIF_FOREACH(netif) {
        if (!net_interface_visible(netif))
            continue;
        struct aether_net_interface *out =
            (struct aether_net_interface *)bytes + count++;
        memset(out, 0, sizeof(*out));
        out->index = netif_get_index(netif);
        out->flags =
            (netif_is_up(netif) ? AETHER_NET_INTERFACE_UP : 0U) |
            (netif_is_link_up(netif) ? AETHER_NET_INTERFACE_LINK_UP : 0U) |
            (netif->flags & (NETIF_FLAG_IGMP | NETIF_FLAG_MLD6)
                 ? AETHER_NET_INTERFACE_MULTICAST
                 : 0U) |
            (netif->flags & NETIF_FLAG_BROADCAST
                 ? AETHER_NET_INTERFACE_BROADCAST
                 : 0U);
        out->mtu = netif->mtu;
        memcpy(out->mac, netif->hwaddr,
               netif->hwaddr_len <= 6 ? netif->hwaddr_len : 6);
        out->name[0] = netif->name[0];
        out->name[1] = netif->name[1];
        bool loopback = netif->name[0] == 'l' && netif->name[1] == 'o';
        if (loopback)
            out->flags |= AETHER_NET_INTERFACE_LOOPBACK;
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
            if (&iface->netif == netif) {
                out->device = iface->identity;
                struct net_device_info info;
                net_device_get_info(&iface->device, &info);
                if (info.wireless)
                    out->flags |= AETHER_NET_INTERFACE_WIRELESS;
                break;
            }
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
    bool managed = completion->tag == NET_CONTROL_FACTORY_TAG;
    if (completion->tag == 0 || managed) {
        if (control.operation != AETHER_NET_HELLO || capability == 0 ||
            completion->flags != AETHER_COMPLETION_CHANNEL ||
            completion->length != 0 || completion->offset != 0)
            goto release;
        struct net_client *old = service->wireless_client;
        if (managed && old && aether_channel_status(old->reply) != AETHER_OK)
            net_client_destroy(service, old);
        struct net_client *client = NULL;
        if (managed && service->wireless_client)
            control.status = AETHER_BUSY;
        else {
            client = new_client(service, completion, capability);
            if (!client)
                control.status = AETHER_NO_MEMORY;
        }
        if (!client) {
            struct aether_message response = {.cookie = completion->cookie,
                                              .control_length =
                                                  sizeof(control)};
            memcpy(response.control, &control, sizeof(control));
            (void)aether_channel_send(capability, &response);
            goto release;
        }
        if (managed)
            service->wireless_client = client;
        answer(service, client, &control, completion->cookie, client->session);
        if (managed && service->wireless_client)
            net_wifi_snapshot(service);
        return; /* The client owns the received reply capability. */
    }
    struct net_client *client =
        uhashmap_get(&service->clients_by_id, completion->tag);
    if (client == NULL || client->owner != completion->sender_program)
        goto release;
    if (control.operation == AETHER_NET_WIFI_REGISTER) {
        if (client != service->wireless_client || !capability ||
            completion->flags != AETHER_COMPLETION_CHANNEL ||
            completion->length || completion->offset)
            goto release;
        int64_t channel = net_wifi_register(control.socket, capability);
        if (channel > 0)
            capability = 0;
        control.status = channel > 0 ? AETHER_OK : (int)channel;
        answer(service, client, &control, completion->cookie,
               channel > 0 ? (aether_handle_t)channel : 0);
        goto release;
    }
    struct net_socket *socket =
        uhashmap_get(&client->identifiers, control.socket);
    control.status = AETHER_INVALID;
    uintptr_t mapping = 0;
    size_t mapped_size = 0;
    void *bytes = NULL;
    size_t capacity = 0;
    aether_handle_t memory = capability;
    uint64_t data_offset = completion->offset;
    if (control.operation == AETHER_NET_ATTACH) {
        if (client->window || !capability || control.socket || control.flags ||
            control.length || control.value || completion->offset ||
            completion->flags != AETHER_COMPLETION_MEMORY ||
            !completion->length || completion->length > AETHER_NET_WINDOW_MAX ||
            completion->length % service->page_size)
            goto respond;
        int64_t address =
            aether_map_any(0, capability, 0, (size_t)completion->length,
                           AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (address < 0) {
            control.status = (int)address;
        } else {
            client->window = capability;
            client->window_mapping = (uintptr_t)address;
            client->window_size = (size_t)completion->length;
            capability = 0;
            control.status = AETHER_OK;
        }
        goto respond;
    }
    if (control.flags & AETHER_NET_SHARED &&
        (control.operation == AETHER_NET_SEND ||
         control.operation == AETHER_NET_RECEIVE)) {
        if (capability || completion->flags || completion->offset ||
            completion->length || !client->window || !socket ||
            socket->protocol != AETHER_NET_TCP ||
            control.value > client->window_size ||
            control.length > client->window_size - control.value ||
            control.length > AETHER_NET_TRANSFER_MAX ||
            (control.flags & AETHER_NET_ERRQUEUE))
            goto respond;
        data_offset = control.value;
        memory = client->window;
        bytes = (void *)(client->window_mapping + control.value);
        capacity = control.length;
        control.flags &= ~AETHER_NET_SHARED;
        control.value = 0;
        goto perform;
    }
    if (capability != 0) {
        if (completion->flags != AETHER_COMPLETION_MEMORY ||
            completion->length > AETHER_NET_TRANSFER_MAX ||
            completion->offset >
                SIZE_MAX - completion->length - service->page_size)
            goto respond;
        capacity = (size_t)completion->length;
        if (socket != NULL && socket->protocol == AETHER_NET_TCP &&
            control.length <= capacity) {
            if (control.operation == AETHER_NET_SEND && socket->pair != NULL)
                goto perform;
            if (control.operation == AETHER_NET_RECEIVE &&
                (control.flags & AETHER_NET_ERRQUEUE) == 0) {
                const struct net_packet *head = socket->received_head;
                if (head == NULL || head->buffer == NULL ||
                    (head->next == NULL && head->buffer->next == NULL))
                    goto perform;
                if (control.length > socket->received_bytes)
                    control.length = (uint32_t)socket->received_bytes;
                capacity = control.length;
                if (capacity == 0)
                    goto perform;
            }
        }
        if (control.operation == AETHER_NET_SEND && control.length != 0 &&
            control.length <= service->page_size &&
            control.length <= capacity) {
            if (client->transfer_size < control.length) {
                void *grown = urealloc(client->transfer_bytes, control.length);
                if (grown != NULL) {
                    client->transfer_bytes = grown;
                    client->transfer_size = control.length;
                }
            }
            if (client->transfer_size >= control.length) {
                bytes = client->transfer_bytes;
                capacity = control.length;
                control.status = aether_memory_read(
                    capability, completion->offset, bytes, capacity);
                if (control.status != AETHER_OK)
                    goto respond;
                goto perform;
            }
        }
        if (control.operation == AETHER_NET_RECEIVE && socket != NULL &&
            ((control.flags & AETHER_NET_ERRQUEUE) != 0
                 ? socket->error_head
                 : socket->received_head) == NULL)
            goto perform;
        uint64_t offset =
            completion->offset & ~((uint64_t)service->page_size - 1U);
        size_t within = (size_t)(completion->offset - offset);
        mapped_size = (within + capacity + service->page_size - 1U) &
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
                service->transfer_owner = NULL;
            }
            result =
                aether_map_any(0, capability, offset, mapped_size, protection);
            if (result >= 0) {
                mapping = (uintptr_t)result;
                service->transfer_mapping = mapping;
                service->transfer_size = mapped_size;
            }
        }
        if (result < 0) {
            control.status = (int)result;
            goto respond;
        }
        service->transfer_owner = client;
        bytes = (uint8_t *)mapping + within;
    } else if (completion->flags != 0 || completion->length != 0 ||
               completion->offset != 0)
        goto respond;
perform:
    if (control.operation == AETHER_NET_CREATE) {
        socket = net_socket_create(service, client, control.address.family,
                                   control.value);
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
    } else if (control.operation == AETHER_NET_RESOLVE) {
        size_t count = 0;
        size_t result_capacity = capacity / sizeof(struct aether_net_address);
        control.status =
            bytes ? resolve_name(service, bytes, control.length, control.value,
                                 bytes, result_capacity, &count)
                  : AETHER_INVALID;
        control.value = (uint32_t)count;
        control.length = (uint32_t)(count * sizeof(struct aether_net_address));
    } else if (control.operation == AETHER_NET_DNS_QUERY) {
        size_t answer_length = 0;
        control.status = bytes
                             ? dns_query_packet(service, bytes, control.length,
                                                bytes, capacity, &answer_length)
                             : AETHER_INVALID;
        control.length = (uint32_t)answer_length;
    } else if (control.operation == AETHER_NET_SET_LINK_UP) {
        struct netif *netif;
        control.status = AETHER_NOT_FOUND;
        NETIF_FOREACH(netif) {
            if (netif_get_index(netif) != control.value ||
                !net_interface_visible(netif))
                continue;
            net_interface_set_up(netif, (control.flags & 1U) != 0);
            net_link_notify(service, netif, NET_LINK_CHANGED);
            control.status = AETHER_OK;
            break;
        }
    } else if (control.operation == AETHER_NET_WIFI_CLOSE && !capability &&
               client == service->wireless_client) {
        net_wifi_close(control.socket);
        control.status = AETHER_OK;
    } else if (control.operation == AETHER_NET_ROUTING) {
        size_t length = 0;
        bool wifi = client == service->wireless_client;
        control.status = net_route_request(
            service, bytes, capacity, control.value, control.flags & 255U,
            (uint32_t)control.reserved, wifi ? control.socket : 0,
            wifi ? control.flags >> 8 : 0, &length);
        control.length = (uint32_t)length;
        control.reserved = 0;
    } else {
        if (socket == NULL)
            control.status = AETHER_BAD_HANDLE;
        else if (control.operation == AETHER_NET_CLOSE) {
            net_socket_destroy(service, socket);
            control.status = AETHER_OK;
        } else
            control.status =
                net_socket_request(service, socket, &control, bytes, capacity,
                                   memory, data_offset);
        if ((control.operation == AETHER_NET_SEND ||
             control.operation == AETHER_NET_RECEIVE) &&
            socket != NULL && socket->protocol == AETHER_NET_TCP) {
            control.flags |=
                AETHER_NET_REPLY_STATE |
                (net_socket_ready(socket) << AETHER_NET_STATE_SHIFT);
            net_socket_quiet(service, socket);
        }
    }
respond:
    answer(service, client, &control, completion->cookie, 0);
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
        while (client->response_head != NULL) {
            struct net_response *response = client->response_head;
            int result = aether_channel_send(client->reply, &response->message);
            if (result == AETHER_OK) {
                client->response_head = response->next;
                if (client->response_head == NULL)
                    client->response_tail = NULL;
                if (response->owned)
                    (void)aether_destroy_handle(response->message.capability);
                if (response->multicast)
                    --client->pending_multicast;
                ufree(response);
                work = true;
            } else {
                if (result != AETHER_BUSY)
                    net_client_destroy(service, client);
                break;
            }
        }
    }
    unsigned budget = 64;
    for (struct net_socket *socket = service->dirty_head, *next;
         socket != NULL && budget != 0; socket = next) {
        next = socket->dirty_next;
        if (socket->client->response_head != NULL)
            continue;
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
            continue;
        net_socket_quiet(service, socket);
        --budget;
        work = true;
    }
    return work;
}
