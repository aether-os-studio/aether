#include "netserver.h"
#include <aether/string.h>
#include <aether/syscall.h>
#include <hooks.h>
#include <lwip/inet.h>
#include <lwip/ip.h>
#include <lwip/priv/tcp_priv.h>

static void install_callbacks(struct net_socket *socket);

static void apply_keepalive(struct net_socket *socket) {
    if (socket->tcp != NULL && !socket->listening) {
        socket->tcp->keep_idle = socket->keepalive.idle * 1000U;
        socket->tcp->keep_intvl = socket->keepalive.interval * 1000U;
        socket->tcp->keep_cnt = socket->keepalive.count;
    }
}

static int tcp_keepalive_option(struct net_socket *socket,
                                struct aether_net_control *control) {
    if (socket->protocol != AETHER_NET_TCP)
        return AETHER_NOT_SUPPORTED;
    uint32_t *value, maximum;
    switch (control->value) {
    case AETHER_NET_TCP_KEEPIDLE:
        value = &socket->keepalive.idle;
        maximum = 32767;
        break;
    case AETHER_NET_TCP_KEEPINTVL:
        value = &socket->keepalive.interval;
        maximum = 32767;
        break;
    case AETHER_NET_TCP_KEEPCNT:
        value = &socket->keepalive.count;
        maximum = 127;
        break;
    default:
        return AETHER_NOT_SUPPORTED;
    }
    if (control->operation == AETHER_NET_GET_OPTION) {
        control->flags = *value;
        return AETHER_OK;
    }
    if (control->flags == 0 || control->flags > maximum)
        return AETHER_INVALID;
    *value = control->flags;
    apply_keepalive(socket);
    return AETHER_OK;
}

static int tcp_info(const struct net_socket *socket,
                    struct aether_net_control *control, void *bytes,
                    size_t capacity) {
    if (socket->protocol != AETHER_NET_TCP)
        return AETHER_NOT_SUPPORTED;
    if (bytes == NULL || capacity < sizeof(struct aether_net_tcp_info))
        return AETHER_NO_SPACE;
    struct aether_net_tcp_info info = {0};
    const struct tcp_pcb *pcb = socket->tcp;
    if (socket->pair != NULL) { /* A local pair reports an established flow. */
        info.state = ESTABLISHED;
        info.mss = TCP_MSS;
        info.receive_window = NET_RECEIVE_BUDGET;
        memcpy(bytes, &info, sizeof(info));
        control->length = sizeof(info);
        return AETHER_OK;
    }
    info.state = pcb != NULL ? pcb->state : CLOSED;
    if (pcb != NULL && !socket->listening) {
        info.mss = tcp_mss(pcb);
        info.retransmits = pcb->nrtx;
        info.rto_us = (uint32_t)pcb->rto * TCP_SLOW_INTERVAL * 1000U;
        info.rtt_us = (uint32_t)pcb->sa * TCP_SLOW_INTERVAL * 1000U / 8U;
        info.rttvar_us = (uint32_t)pcb->sv * TCP_SLOW_INTERVAL * 1000U / 4U;
        info.congestion_window = pcb->cwnd;
        info.slow_start_threshold = pcb->ssthresh;
        info.receive_window = pcb->rcv_wnd;
        info.options = ((pcb->flags & TF_TIMESTAMP) ? 1U : 0U) |
                       ((pcb->flags & TF_WND_SCALE) ? 4U : 0U) |
                       ((pcb->flags & TF_SACK) ? 2U : 0U);
        info.window_scale = pcb->snd_scale | ((uint32_t)pcb->rcv_scale << 4);
        for (const struct tcp_seg *seg = pcb->unacked; seg != NULL;
             seg = seg->next)
            ++info.unacked;
    }
    memcpy(bytes, &info, sizeof(info));
    control->length = sizeof(info);
    return AETHER_OK;
}
static uint8_t lifetime_id;
static bool lifetime_allocated;
static void destroyed_tcp(uint8_t id, void *context) {
    (void)id;
    struct net_socket *socket = context;
    if (socket == NULL)
        return;
    socket->tcp = NULL;
    socket->eof = true;
    socket->connected = false;
    net_socket_changed(net_active_service(), socket);
}
static const struct tcp_ext_arg_callbacks lifetime_callbacks = {
    .destroy = destroyed_tcp};

void net_socket_changed(struct net_service *service,
                        struct net_socket *socket) {
    if (socket->dirty)
        return;
    socket->dirty = true;
    socket->dirty_previous = service->dirty_tail;
    if (service->dirty_tail != NULL)
        service->dirty_tail->dirty_next = socket;
    else
        service->dirty_head = socket;
    service->dirty_tail = socket;
}

void net_socket_quiet(struct net_service *service, struct net_socket *socket) {
    if (!socket->dirty)
        return;
    if (socket->dirty_previous != NULL)
        socket->dirty_previous->dirty_next = socket->dirty_next;
    else
        service->dirty_head = socket->dirty_next;
    if (socket->dirty_next != NULL)
        socket->dirty_next->dirty_previous = socket->dirty_previous;
    else
        service->dirty_tail = socket->dirty_previous;
    socket->dirty = false;
    socket->dirty_next = socket->dirty_previous = NULL;
}

static struct net_socket *allocate_socket(struct net_service *service,
                                          struct net_client *client,
                                          uint32_t family, uint32_t protocol) {
    if (service->next_socket == 0 ||
        !uhashmap_reserve(&client->identifiers, client->identifiers.count + 1))
        return NULL;
    struct net_socket *socket = ucalloc(1, sizeof(*socket));
    if (socket == NULL)
        return NULL;
    socket->client = client;
    socket->id = service->next_socket++;
    socket->protocol = protocol;
    socket->family = family;
    socket->keepalive = (struct net_tcp_keepalive){
        TCP_KEEPIDLE_DEFAULT / 1000U, TCP_KEEPINTVL_DEFAULT / 1000U,
        TCP_KEEPCNT_DEFAULT};
    socket->backlog = 128;
    socket->next = client->sockets;
    if (socket->next != NULL)
        socket->next->previous = socket;
    client->sockets = socket;
    (void)uhashmap_put(&client->identifiers, socket->id, socket);
    return socket;
}

static err_t receive_tcp(void *context, struct tcp_pcb *pcb,
                         struct pbuf *packet, err_t error) {
    struct net_socket *socket = context;
    if (error != ERR_OK)
        return error;
    if (packet == NULL) {
        socket->eof = true;
        net_socket_changed(net_active_service(), socket);
        return ERR_OK;
    }
    if (socket->shut_read) {
        tcp_recved(pcb, packet->tot_len);
        pbuf_free(packet);
        return ERR_OK;
    }
    if (packet->tot_len > TCP_WND - socket->received_bytes)
        return ERR_MEM; /* lwIP retains refused data and applies receive
                           pressure. */
    struct net_packet *received = ucalloc(1, sizeof(*received));
    if (received == NULL)
        return ERR_MEM;
    received->buffer = packet;
    if (socket->received_tail != NULL)
        socket->received_tail->next = received;
    else
        socket->received_head = received;
    socket->received_tail = received;
    socket->received_bytes += packet->tot_len;
    ++socket->received_packets;
    net_socket_changed(net_active_service(), socket);
    return ERR_OK;
}

static void failed_tcp(void *context, err_t error) {
    struct net_socket *socket = context;
    socket->tcp = NULL; /* lwIP has already freed the PCB. */
    bool was_connecting = socket->connecting;
    socket->connecting = false;
    socket->connected = false;
    socket->error = error == ERR_CLSD ? AETHER_OK
                                      : (error == ERR_RST && was_connecting
                                             ? AETHER_NET_CONNECTION_REFUSED
                                             : net_error(error));
    socket->eof = true;
    if (socket->listener != NULL) {
        struct net_socket *listener = socket->listener;
        net_socket_destroy(net_active_service(), socket);
        net_socket_changed(net_active_service(), listener);
        return;
    }
    net_socket_changed(net_active_service(), socket);
}

static err_t connected_tcp(void *context, struct tcp_pcb *pcb, err_t error) {
    struct net_socket *socket = context;
    (void)pcb;
    socket->connecting = false;
    socket->connected = error == ERR_OK;
    socket->error = net_error(error);
    net_socket_changed(net_active_service(), socket);
    return ERR_OK;
}

static err_t sent_tcp(void *context, struct tcp_pcb *pcb, uint16_t length) {
    (void)pcb;
    (void)length;
    net_socket_changed(net_active_service(), context);
    return ERR_OK;
}

static err_t accept_tcp(void *context, struct tcp_pcb *pcb, err_t error) {
    struct net_socket *listener = context;
    if (error != ERR_OK || listener->pending >= listener->backlog) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    struct net_socket *socket =
        allocate_socket(net_active_service(), listener->client,
                        listener->family, AETHER_NET_TCP);
    if (socket == NULL) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    socket->tcp = pcb;
    socket->keepalive = listener->keepalive;
    apply_keepalive(socket);
    socket->connected = true;
    socket->listener = listener;
    install_callbacks(socket);
    tcp_backlog_delayed(pcb);
    if (listener->accept_tail != NULL)
        listener->accept_tail->accept_next = socket;
    else
        listener->accept_head = socket;
    listener->accept_tail = socket;
    ++listener->pending;
    net_socket_changed(net_active_service(), listener);
    return ERR_OK;
}

static void install_callbacks(struct net_socket *socket) {
    if (!lifetime_allocated) {
        lifetime_id = tcp_ext_arg_alloc_id();
        lifetime_allocated = true;
    }
    tcp_ext_arg_set_callbacks(socket->tcp, lifetime_id, &lifetime_callbacks);
    tcp_ext_arg_set(socket->tcp, lifetime_id, socket);
    tcp_arg(socket->tcp, socket);
    tcp_recv(socket->tcp, receive_tcp);
    tcp_sent(socket->tcp, sent_tcp);
    tcp_err(socket->tcp, failed_tcp);
}

static void receive_udp(void *context, struct udp_pcb *pcb, struct pbuf *packet,
                        const ip_addr_t *source, uint16_t port) {
    struct net_socket *socket = context;
    if (socket->filter != NULL) {
        /* lwIP leaves the IP/UDP headers in the first RX buffer. Temporarily
           restore that view for the same BPF offsets Linux supplies on UDP. */
        uint16_t headers = (uint16_t)(ip_current_header_tot_len() + 8U);
        if (pbuf_add_header_force(packet, headers) != 0) {
            pbuf_free(packet);
            return;
        }
        uint32_t accepted = net_filter_run(socket, packet);
        (void)pbuf_remove_header(packet, headers);
        if (accepted <= headers) {
            pbuf_free(packet);
            return;
        }
        if (accepted - headers < packet->tot_len)
            pbuf_realloc(packet, (uint16_t)(accepted - headers));
    }
    (void)pcb;
    if (socket->shut_read || socket->received_packets >= 512 ||
        packet->tot_len > NET_RECEIVE_BUDGET - socket->received_bytes) {
        pbuf_free(packet);
        return;
    }
    struct net_packet *received = ucalloc(1, sizeof(*received));
    if (received == NULL) {
        pbuf_free(packet);
        return;
    }
    received->buffer = packet;
    received->source = *source;
    received->port = port;
    received->hop_limit = IP_IS_V6(source) ? IP6H_HOPLIM(ip6_current_header())
                                           : IPH_TTL(ip4_current_header());
    if (socket->timestamp)
        received->timestamp = (uint64_t)aether_clock(AETHER_CLOCK_REALTIME);
    if (socket->received_tail != NULL)
        socket->received_tail->next = received;
    else
        socket->received_head = received;
    socket->received_tail = received;
    socket->received_bytes += packet->tot_len;
    ++socket->received_packets;
    net_socket_changed(net_active_service(), socket);
}

struct net_socket *net_socket_create(struct net_service *service,
                                     struct net_client *client, uint32_t family,
                                     uint32_t protocol) {
    if (family == 17 && (protocol == AETHER_NET_PACKET_RAW ||
                         protocol == AETHER_NET_PACKET_DGRAM)) {
        struct net_socket *socket =
            allocate_socket(service, client, family, protocol);
        if (socket != NULL) {
            socket->packet_next = service->packet_sockets;
            service->packet_sockets = socket;
        }
        return socket;
    }
    if ((family != 2 && family != 10) ||
        (protocol != AETHER_NET_TCP && protocol != AETHER_NET_UDP &&
         protocol != AETHER_NET_PING))
        return NULL;
    struct net_socket *socket =
        allocate_socket(service, client, family, protocol);
    if (socket == NULL)
        return NULL;
    uint8_t ip_type = family == 2 ? IPADDR_TYPE_V4 : IPADDR_TYPE_V6;
    if (protocol == AETHER_NET_TCP) {
        socket->tcp = tcp_new_ip_type(ip_type);
        if (socket->tcp == NULL)
            goto failed;
        install_callbacks(socket);
    } else if (protocol == AETHER_NET_UDP) {
        socket->udp = udp_new_ip_type(ip_type);
        if (socket->udp == NULL)
            goto failed;
        udp_recv(socket->udp, receive_udp, socket);
    } else if (net_ping_init(socket) != AETHER_OK)
        goto failed;
    return socket;
failed:
    net_socket_destroy(service, socket);
    return NULL;
}

uint32_t net_socket_ready(const struct net_socket *socket) {
    uint32_t ready = 0;
    if (socket->received_head != NULL || socket->pending != 0 || socket->eof ||
        socket->shut_read)
        ready |= AETHER_NET_READABLE;
    /* A pair is writable while its peer has receive budget, which is the
     * window a stream socket would advertise. */
    if (!socket->shut_write &&
        ((socket->protocol != AETHER_NET_TCP) ||
         (socket->pair != NULL
              ? socket->pair->received_bytes < NET_RECEIVE_BUDGET
              : socket->connected && socket->tcp != NULL &&
                    tcp_sndbuf(socket->tcp) != 0)))
        ready |= AETHER_NET_WRITABLE;
    if (socket->error != 0 || socket->error_head != NULL)
        ready |= AETHER_NET_ERROR;
    if (socket->eof || socket->shut_read) {
        ready |= AETHER_NET_READ_HANGUP;
        if (socket->protocol == AETHER_NET_TCP && socket->error == 0 &&
            socket->received_head == NULL)
            ready |= AETHER_NET_EOF;
        if (socket->shut_write || !socket->connected)
            ready |= AETHER_NET_HANGUP;
    }
    return ready;
}

static int decode_address(const struct net_socket *socket,
                          const struct aether_net_address *address,
                          ip_addr_t *ip, uint16_t *port) {
    if (address->family != socket->family)
        return AETHER_INVALID;
    memset(ip, 0, sizeof(*ip));
    if (address->family == 2) {
        IP_SET_TYPE_VAL(*ip, IPADDR_TYPE_V4);
        memcpy(&ip->u_addr.ip4.addr, address->bytes, 4);
    } else {
        IP_SET_TYPE_VAL(*ip, IPADDR_TYPE_V6);
        memcpy(ip->u_addr.ip6.addr, address->bytes, 16);
        if (address->scope > UINT8_MAX)
            return AETHER_INVALID;
        ip6_addr_set_zone(&ip->u_addr.ip6, (uint8_t)address->scope);
    }
    *port = lwip_ntohs(address->port);
    return AETHER_OK;
}

static void encode_address(const ip_addr_t *ip, uint16_t port,
                           struct aether_net_address *address) {
    memset(address, 0, sizeof(*address));
    address->family = IP_IS_V6(ip) ? 10 : 2;
    address->port = lwip_htons(port);
    memcpy(address->bytes, &ip->u_addr, IP_IS_V6(ip) ? 16U : 4U);
    if (IP_IS_V6(ip))
        address->scope = ip6_addr_zone(&ip->u_addr.ip6);
}

static void free_received(struct net_socket *socket) {
    while (socket->received_head != NULL) {
        struct net_packet *packet = socket->received_head;
        socket->received_head = packet->next;
        if (packet->buffer != NULL)
            pbuf_free(packet->buffer);
        ufree(packet);
    }
    socket->received_tail = NULL;
    while (socket->error_head != NULL) {
        struct net_packet *packet = socket->error_head;
        socket->error_head = packet->next;
        pbuf_free(packet->buffer);
        ufree(packet);
    }
    socket->error_tail = NULL;
    socket->received_bytes = socket->received_packets = 0;
}

void net_socket_destroy(struct net_service *service,
                        struct net_socket *socket) {
    if (socket->pair != NULL) {
        struct net_socket *peer = socket->pair;
        peer->pair = NULL;
        peer->eof = true;
        /* Data the closer never read makes the end a reset, not a finish. */
        if (socket->received_head != NULL)
            peer->error = AETHER_NET_CONNECTION_RESET;
        net_socket_changed(service, peer);
    }
    while (socket->accept_head != NULL) {
        struct net_socket *child = socket->accept_head;
        socket->accept_head = child->accept_next;
        child->listener = NULL;
        net_socket_destroy(service, child);
    }
    if (socket->listener != NULL) {
        struct net_socket *listener = socket->listener;
        struct net_socket **link = &listener->accept_head;
        struct net_socket *previous = NULL;
        while (*link != NULL && *link != socket) {
            previous = *link;
            link = &(*link)->accept_next;
        }
        if (*link != NULL) {
            *link = socket->accept_next;
            if (listener->accept_tail == socket)
                listener->accept_tail = previous;
            --listener->pending;
            if (socket->tcp == NULL && listener->tcp != NULL)
                --((struct tcp_pcb_listen *)listener->tcp)->accepts_pending;
        }
    }
    if (socket->tcp != NULL) {
        tcp_ext_arg_set(socket->tcp, lifetime_id, NULL);
        tcp_arg(socket->tcp, NULL);
        if (socket->listening)
            tcp_accept(socket->tcp, NULL);
        else {
            tcp_recv(socket->tcp, NULL);
            tcp_sent(socket->tcp, NULL);
            tcp_err(socket->tcp, NULL);
        }
        if (tcp_close(socket->tcp) != ERR_OK)
            tcp_abort(socket->tcp);
    }
    if (socket->udp != NULL)
        udp_remove(socket->udp);
    net_ping_destroy(socket);
    free_received(socket);
    ufree(socket->filter);
    if (socket->family == 17) {
        struct net_socket **link = &service->packet_sockets;
        while (*link != NULL && *link != socket)
            link = &(*link)->packet_next;
        if (*link != NULL)
            *link = socket->packet_next;
    }
    if (socket->dirty) {
        if (socket->dirty_previous != NULL)
            socket->dirty_previous->dirty_next = socket->dirty_next;
        else
            service->dirty_head = socket->dirty_next;
        if (socket->dirty_next != NULL)
            socket->dirty_next->dirty_previous = socket->dirty_previous;
        else
            service->dirty_tail = socket->dirty_previous;
    }
    if (socket->previous != NULL)
        socket->previous->next = socket->next;
    else
        socket->client->sockets = socket->next;
    if (socket->next != NULL)
        socket->next->previous = socket->previous;
    (void)uhashmap_remove(&socket->client->identifiers, socket->id);
    ufree(socket);
}

/* Loopback is 127/8 for IPv4 and ::1 for IPv6. */
static bool loopback_destination(const struct aether_net_address *address) {
    if (address->family == 2)
        return address->bytes[0] == 127;
    if (address->family == 10) {
        for (size_t index = 0; index < 15; ++index)
            if (address->bytes[index] != 0)
                return false;
        return address->bytes[15] == 1;
    }
    return false;
}

static struct net_socket *find_listener(struct net_service *service,
                                        const ip_addr_t *ip, uint16_t port) {
    for (struct net_client *client = service->clients; client != NULL;
         client = client->next)
        for (struct net_socket *socket = client->sockets; socket != NULL;
             socket = socket->next)
            if (socket->listening && socket->tcp != NULL &&
                socket->tcp->local_port == port &&
                (ip_addr_isany(&socket->tcp->local_ip) ||
                 ip_addr_cmp(&socket->tcp->local_ip, ip)))
                return socket;
    return NULL;
}

/* A local port that is free, so two pairs cannot report the same one. */
static uint16_t pair_port(struct net_service *service) {
    for (unsigned attempt = 0; attempt < 0x8000; ++attempt) {
        uint16_t port = service->next_pair_port++;
        if (service->next_pair_port < 1024)
            service->next_pair_port = 32768;
        if (aether_lwip_tcp_port_used(port) == 0)
            return port;
    }
    return 0;
}

/* A connection whose both ends live in this service never touches the wire:
 * no segmentation, ACKs or timers, one copy per direction. */
static int pair_connect(struct net_service *service, struct net_socket *socket,
                        const struct aether_net_address *destination,
                        const ip_addr_t *ip, uint16_t port) {
    struct net_socket *listener = find_listener(service, ip, port);
    if (listener == NULL)
        return AETHER_NET_CONNECTION_REFUSED;
    if (listener->pending >= listener->backlog)
        return AETHER_NOT_SUPPORTED; /* the stack drops and the peer retries */
    uint16_t local_port = socket->tcp->local_port;
    if (local_port == 0) {
        local_port = pair_port(service);
        if (local_port == 0)
            return AETHER_NOT_SUPPORTED; /* fall back to the protocol stack */
    }
    struct net_socket *peer = allocate_socket(service, listener->client,
                                              listener->family, AETHER_NET_TCP);
    if (peer == NULL)
        return AETHER_NO_MEMORY;
    struct aether_net_address local = {0};
    local.family = destination->family;
    local.port = lwip_htons(local_port);
    if (!ip_addr_isany(&socket->tcp->local_ip))
        memcpy(local.bytes, &socket->tcp->local_ip.u_addr,
               destination->family == 2 ? 4 : 16);
    else if (destination->family == 2) {
        const uint8_t loopback[4] = {127, 0, 0, 1};
        memcpy(local.bytes, loopback, 4);
    } else
        local.bytes[15] = 1;
    /* The connecting block held nothing but its bound name. */
    tcp_ext_arg_set(socket->tcp, lifetime_id, NULL);
    tcp_arg(socket->tcp, NULL);
    tcp_recv(socket->tcp, NULL);
    tcp_sent(socket->tcp, NULL);
    tcp_err(socket->tcp, NULL);
    if (tcp_close(socket->tcp) != ERR_OK)
        tcp_abort(socket->tcp);
    socket->tcp = NULL;
    socket->local_address = local;
    socket->remote_address = *destination;
    peer->local_address = *destination;
    peer->remote_address = local;
    peer->keepalive = listener->keepalive;
    socket->pair = peer;
    peer->pair = socket;
    socket->connected = true;
    peer->connected = true;
    peer->listener = listener;
    if (listener->accept_tail != NULL)
        listener->accept_tail->accept_next = peer;
    else
        listener->accept_head = peer;
    listener->accept_tail = peer;
    ++listener->pending;
    /* Count against the listener as the stack would, so an overflowing SYN is
     * dropped before it reaches the accept callback. */
    ++((struct tcp_pcb_listen *)listener->tcp)->accepts_pending;
    net_socket_changed(service, peer);
    net_socket_changed(service, listener);
    /* The connecting socket hears it is writable only from an event; a pair
     * has no handshake to send one. */
    net_socket_changed(service, socket);
    return AETHER_OK;
}

static int pair_send(struct net_service *service, struct net_socket *socket,
                     struct aether_net_control *control, const void *bytes,
                     aether_handle_t memory, uint64_t offset) {
    struct net_socket *peer = socket->pair;
    if (peer->shut_read) /* Read-shut peers discard, as a stack would. */
        return AETHER_OK;
    size_t room = peer->received_bytes < NET_RECEIVE_BUDGET
                      ? NET_RECEIVE_BUDGET - peer->received_bytes
                      : 0;
    uint32_t amount = control->length < room ? control->length : (uint32_t)room;
    if (amount == 0 && control->length != 0)
        return AETHER_BUSY;
    if (amount != 0) {
        struct net_packet *received = umalloc(sizeof(*received) + amount);
        if (received == NULL)
            return AETHER_NO_MEMORY;
        *received = (struct net_packet){.length = amount};
        if (bytes) {
            memcpy(received->payload, bytes, amount);
        } else {
            int result =
                aether_memory_read(memory, offset, received->payload, amount);
            if (result != AETHER_OK) {
                ufree(received);
                return result;
            }
        }
        if (peer->received_tail != NULL)
            peer->received_tail->next = received;
        else
            peer->received_head = received;
        peer->received_tail = received;
        peer->received_bytes += amount;
        ++peer->received_packets;
        net_socket_changed(service, peer);
    }
    control->length = amount;
    net_socket_changed(service, socket);
    return AETHER_OK;
}

/* Take one queued connection off a listener, settling its backlog count. */
static int take_accepted(struct net_socket *listener,
                         struct net_socket **accepted) {
    struct net_socket *socket = listener->accept_head;
    if (socket == NULL)
        return AETHER_BUSY;
    listener->accept_head = socket->accept_next;
    if (listener->accept_head == NULL)
        listener->accept_tail = NULL;
    --listener->pending;
    socket->listener = NULL;
    socket->accept_next = NULL;
    if (socket->tcp != NULL)
        tcp_backlog_accepted(socket->tcp);
    else
        --((struct tcp_pcb_listen *)listener->tcp)->accepts_pending;
    *accepted = socket;
    return AETHER_OK;
}

static int receive_bytes(struct net_socket *socket,
                         struct aether_net_control *control, void *bytes,
                         size_t capacity, aether_handle_t memory,
                         uint64_t offset) {
    if (control->length > capacity)
        return AETHER_INVALID;
    if (control->length == 0 && socket->protocol == AETHER_NET_TCP)
        return AETHER_OK;
    bool errors = (control->flags & AETHER_NET_ERRQUEUE) != 0;
    struct net_packet **head =
        errors ? &socket->error_head : &socket->received_head;
    struct net_packet **tail =
        errors ? &socket->error_tail : &socket->received_tail;
    if (*head == NULL) {
        control->length = 0;
        if (errors)
            return AETHER_BUSY;
        if (socket->shut_read || socket->eof)
            return AETHER_OK;
        int result = socket->error != 0 ? socket->error : AETHER_BUSY;
        if (result == AETHER_BUSY && socket->protocol == AETHER_NET_TCP &&
            !socket->connected && !socket->connecting)
            result = AETHER_NET_NOT_CONNECTED;
        if (socket->protocol != AETHER_NET_TCP && socket->error != 0) {
            socket->error = 0;
            net_socket_changed(net_active_service(), socket);
        }
        return result;
    }
    size_t copied = 0;
    size_t offered = control->length;
    bool peek = (control->flags & AETHER_NET_PEEK) != 0;
    struct net_packet *packet = *head;
    while (packet != NULL) {
        size_t available = (packet->buffer != NULL ? packet->buffer->tot_len
                                                   : packet->length) -
                           packet->offset;
        size_t amount = control->length - copied;
        if (amount > available)
            amount = available;
        if (amount != 0) {
            if (bytes == NULL) {
                if (packet->buffer != NULL &&
                    packet->offset + amount > packet->buffer->len)
                    return AETHER_FAULT;
                const uint8_t *source = packet->buffer != NULL
                                            ? packet->buffer->payload
                                            : packet->payload;
                int result = aether_memory_write(
                    memory, offset + copied, source + packet->offset, amount);
                if (result != AETHER_OK) {
                    if (copied == 0)
                        return result;
                    break;
                }
            } else if (packet->buffer == NULL) {
                memcpy((uint8_t *)bytes + copied,
                       packet->payload + packet->offset, amount);
            } else if (pbuf_copy_partial(packet->buffer,
                                         (uint8_t *)bytes + copied,
                                         (uint16_t)amount,
                                         (uint16_t)packet->offset) != amount)
                return AETHER_FAULT;
        }
        copied += amount;
        if (socket->protocol != AETHER_NET_TCP) {
            if (socket->family == 17)
                control->address = packet->address;
            else
                encode_address(&packet->source, packet->port,
                               &control->address);
            control->value = packet->buffer->tot_len;
            control->flags |= (uint32_t)packet->hop_limit
                              << AETHER_NET_HOPLIMIT_SHIFT;
            control->reserved = packet->timestamp;
            if (errors && capacity - offered >= sizeof(packet->error)) {
                memcpy((uint8_t *)bytes + offered, &packet->error,
                       sizeof(packet->error));
                control->flags |= AETHER_NET_ERROR_INFO;
            }
            if (amount < available)
                control->flags |= AETHER_NET_TRUNCATED;
        }
        struct net_packet *next = packet->next;
        if (!peek) {
            if (socket->protocol != AETHER_NET_TCP || amount == available) {
                *head = next;
                if (next == NULL)
                    *tail = NULL;
                socket->received_bytes -=
                    socket->protocol != AETHER_NET_TCP ? available : amount;
                --socket->received_packets;
                if (packet->buffer != NULL)
                    pbuf_free(packet->buffer);
                ufree(packet);
            } else {
                packet->offset += (uint32_t)amount;
                socket->received_bytes -= amount;
            }
            if (socket->tcp != NULL && amount != 0)
                tcp_recved(socket->tcp, (uint16_t)amount);
        }
        if (socket->protocol != AETHER_NET_TCP || copied == control->length)
            break;
        packet = next;
    }
    control->length = (uint32_t)copied;
    if (errors && !peek)
        socket->error = 0;
    /* Consumed data releases a Nagle-held sender only once its ACK has left,
     * so a pending delayed ACK goes out now instead of at the fast timer. */
    if (socket->tcp != NULL && !peek && copied != 0 &&
        (socket->tcp->flags & TF_ACK_DELAY) != 0) {
        tcp_ack_now(socket->tcp);
        tcp_output(socket->tcp);
    }
    if (!peek && socket->pair != NULL) /* budget freed is a peer unblocked */
        net_socket_changed(net_active_service(), socket->pair);
    net_socket_changed(net_active_service(), socket);
    return AETHER_OK;
}

int net_socket_request(struct net_service *service, struct net_socket *socket,
                       struct aether_net_control *control, void *bytes,
                       size_t capacity, aether_handle_t memory,
                       uint64_t offset) {
    if (control->operation == AETHER_NET_PENDING) {
        if (socket->listening)
            return AETHER_INVALID;
        control->length =
            socket->protocol == AETHER_NET_TCP
                ? (uint32_t)socket->received_bytes
            : socket->received_head == NULL
                ? 0U
                : (uint32_t)(socket->received_head->buffer->tot_len -
                             socket->received_head->offset);
        return AETHER_OK;
    }
    if (control->operation == AETHER_NET_OPTION && control->value == 26)
        return net_filter_install(socket, bytes, capacity);
    if (socket->family == 17 && control->operation != AETHER_NET_RECEIVE &&
        control->operation != AETHER_NET_STATUS)
        return net_packet_request(socket, control, bytes, capacity);
    if (socket->protocol == AETHER_NET_PING &&
        (control->operation == AETHER_NET_BIND ||
         control->operation == AETHER_NET_CONNECT ||
         control->operation == AETHER_NET_SEND ||
         control->operation == AETHER_NET_ADDRESS))
        return net_ping_request(socket, control, bytes, capacity);
    ip_addr_t ip;
    uint16_t port;
    err_t error;
    switch (control->operation) {
    case AETHER_NET_TCP_INFO:
        return tcp_info(socket, control, bytes, capacity);
    case AETHER_NET_GET_OPTION:
        return tcp_keepalive_option(socket, control);
    case AETHER_NET_BIND:
        if (decode_address(socket, &control->address, &ip, &port) != AETHER_OK)
            return AETHER_INVALID;
        return net_error(socket->udp != NULL
                             ? udp_bind(socket->udp, &ip, port)
                             : (socket->tcp != NULL
                                    ? tcp_bind(socket->tcp, &ip, port)
                                    : ERR_CONN));
    case AETHER_NET_DISCONNECT:
        if (socket->udp == NULL)
            return AETHER_NOT_SUPPORTED;
        udp_disconnect(socket->udp);
        socket->connected = false;
        socket->error = 0;
        net_socket_changed(service, socket);
        return AETHER_OK;
    case AETHER_NET_CONNECT:
        if (socket->error != 0)
            return socket->error;
        if (socket->connecting)
            return AETHER_BUSY;
        if (socket->connected)
            return AETHER_NET_ALREADY_CONNECTED;
        if (decode_address(socket, &control->address, &ip, &port) !=
                AETHER_OK ||
            port == 0)
            return AETHER_INVALID;
        if (socket->protocol == AETHER_NET_TCP && socket->tcp != NULL &&
            !socket->listening && socket->interface == 0 &&
            loopback_destination(&control->address)) {
            int result =
                pair_connect(service, socket, &control->address, &ip, port);
            if (result != AETHER_NOT_SUPPORTED)
                return result;
        }
        if (socket->udp != NULL) {
            error = udp_connect(socket->udp, &ip, port);
            socket->connected = error == ERR_OK;
        } else {
            if (socket->tcp == NULL || socket->listening)
                return AETHER_INVALID;
            error = tcp_connect(socket->tcp, &ip, port, connected_tcp);
            socket->connecting = error == ERR_OK;
            netif_poll_all();
        }
        net_socket_changed(service, socket);
        if (socket->error != 0)
            return socket->error;
        return error == ERR_OK && socket->connecting ? AETHER_BUSY
                                                     : net_error(error);
    case AETHER_NET_LISTEN:
        if (socket->tcp == NULL || socket->udp != NULL)
            return AETHER_NOT_SUPPORTED;
        if (socket->connected || socket->connecting)
            return AETHER_INVALID;
        socket->backlog = control->value != 0 ? control->value : 1;
        if (socket->backlog > UINT8_MAX)
            socket->backlog = UINT8_MAX;
        if (!socket->listening) {
            /* lwIP copies the extension arguments into a new listening PCB
             * and destroys the old PCB. That replacement does not close the
             * socket: transfer its lifetime owner after the conversion. */
            tcp_ext_arg_set(socket->tcp, lifetime_id, NULL);
            struct tcp_pcb *listener = tcp_listen_with_backlog_and_err(
                socket->tcp, (uint8_t)socket->backlog, &error);
            if (listener == NULL) {
                tcp_ext_arg_set(socket->tcp, lifetime_id, socket);
                return net_error(error);
            }
            tcp_ext_arg_set(listener, lifetime_id, socket);
            socket->tcp = listener;
            socket->listening = true;
            tcp_arg(listener, socket);
            tcp_accept(listener, accept_tcp);
        } else
            tcp_backlog_set(socket->tcp, (uint8_t)socket->backlog);
        return AETHER_OK;
    case AETHER_NET_ACCEPT: {
        if (!socket->listening)
            return AETHER_INVALID;
        struct net_socket *accepted;
        if (take_accepted(socket, &accepted) != AETHER_OK)
            return AETHER_BUSY;
        control->socket = accepted->id;
        control->flags = net_socket_ready(accepted);
        if (accepted->tcp != NULL)
            encode_address(&accepted->tcp->remote_ip,
                           accepted->tcp->remote_port, &control->address);
        else
            control->address = accepted->remote_address;
        net_socket_changed(service, socket);
        return AETHER_OK;
    }
    case AETHER_NET_SEND:
        if (socket->shut_write)
            return AETHER_CLOSED;
        if (control->length > capacity)
            return AETHER_INVALID;
        if (socket->udp != NULL &&
            control->length > (socket->family == 2 ? 65507U : 65527U))
            return AETHER_NET_MESSAGE_SIZE;
        if (socket->udp != NULL) {
            struct pbuf *packet =
                pbuf_alloc(PBUF_TRANSPORT, (uint16_t)control->length, PBUF_REF);
            if (packet == NULL)
                return AETHER_NO_MEMORY;
            /* Reference the client's shared memory through the complete output.
               The NIC copies directly from the pbuf chain into its DMA slot. */
            packet->payload = bytes;
            if (control->address.family != 0) {
                if (decode_address(socket, &control->address, &ip, &port) !=
                    AETHER_OK) {
                    pbuf_free(packet);
                    return AETHER_INVALID;
                }
                error = udp_sendto(socket->udp, packet, &ip, port);
            } else
                error = udp_send(socket->udp, packet);
            pbuf_free(packet);
        } else {
            if (socket->pair != NULL)
                return pair_send(service, socket, control, bytes, memory,
                                 offset);
            if (socket->error != 0)
                return socket->error;
            if (!socket->connected || socket->tcp == NULL)
                return AETHER_NET_NOT_CONNECTED;
            uint32_t amount = control->length;
            if (amount > tcp_sndbuf(socket->tcp))
                amount = tcp_sndbuf(socket->tcp);
            if (amount == 0 && control->length != 0)
                return AETHER_BUSY;
            /* A send may return before ACK. */
            uint32_t queued = 0;
            error = ERR_OK;
            while (queued < amount) {
                uint32_t remaining = amount - queued;
                uint16_t part =
                    remaining > UINT16_MAX ? UINT16_MAX : (uint16_t)remaining;
                error = tcp_write(socket->tcp, (uint8_t *)bytes + queued, part,
                                  TCP_WRITE_FLAG_COPY);
                if (error != ERR_OK)
                    break;
                queued += part;
            }
            if (queued != 0) {
                control->length = queued;
                (void)tcp_output(socket->tcp);
                error = ERR_OK;
            } else if (error == ERR_MEM)
                return AETHER_BUSY;
        }
        net_socket_changed(service, socket);
        return net_error(error);
    case AETHER_NET_RECEIVE:
        return receive_bytes(socket, control, bytes, capacity, memory, offset);
    case AETHER_NET_STATUS: {
        bool consume = control->flags == 1;
        control->flags = net_socket_ready(socket);
        control->value =
            socket->connected ? 1U : (socket->connecting ? 2U : 0U);
        int result = socket->error;
        if (consume)
            socket->error = 0;
        return result;
    }
    case AETHER_NET_ADDRESS:
        if (control->value != 0 && !socket->connected)
            return AETHER_NET_NOT_CONNECTED;
        if (socket->udp != NULL) {
            const ip_addr_t *address = control->value != 0
                                           ? &socket->udp->remote_ip
                                           : &socket->udp->local_ip;
            if (control->value == 0 && socket->connected &&
                ip_addr_isany(address)) {
                struct netif *netif =
                    ip_route(address, &socket->udp->remote_ip);
                if (netif != NULL)
                    address =
                        ip_netif_get_local_ip(netif, &socket->udp->remote_ip);
            }
            if (address == NULL)
                return AETHER_NET_NETWORK_UNREACHABLE;
            encode_address(address,
                           control->value != 0 ? socket->udp->remote_port
                                               : socket->udp->local_port,
                           &control->address);
        } else if (socket->tcp != NULL) {
            encode_address(control->value != 0 ? &socket->tcp->remote_ip
                                               : &socket->tcp->local_ip,
                           control->value != 0 ? socket->tcp->remote_port
                                               : socket->tcp->local_port,
                           &control->address);
        } else if (socket->local_address.family != 0)
            control->address = control->value != 0 ? socket->remote_address
                                                   : socket->local_address;
        else
            return AETHER_NET_NOT_CONNECTED;
        return AETHER_OK;
    case AETHER_NET_SHUTDOWN:
        if (control->value > 2)
            return AETHER_INVALID;
        if (!socket->connected)
            return AETHER_NET_NOT_CONNECTED;
        if (socket->tcp != NULL) {
            /* Keep the receive callback attached even after SHUT_RD. */
            error = control->value != 0 && !socket->shut_write
                        ? tcp_shutdown(socket->tcp, 0, 1)
                        : ERR_OK;
            if (error != ERR_OK)
                return net_error(error);
        }
        if (control->value != 1) {
            socket->shut_read = true;
            free_received(socket);
        }
        if (control->value != 0) {
            socket->shut_write = true;
            if (socket->pair != NULL) {
                socket->pair->eof = true;
                net_socket_changed(service, socket->pair);
            }
        }
        net_socket_changed(service, socket);
        return AETHER_OK;
    case AETHER_NET_OPTION:
        if (control->value >= AETHER_NET_TCP_KEEPIDLE &&
            control->value <= AETHER_NET_TCP_KEEPCNT)
            return tcp_keepalive_option(socket, control);
        if (control->value == 62) { /* SO_BINDTOIFINDEX */
            struct netif *netif = NULL, *candidate;
            NETIF_FOREACH(candidate)
            if (netif_get_index(candidate) == control->flags)
                netif = candidate;
            if (control->flags != 0 && netif == NULL)
                return AETHER_NOT_FOUND;
            socket->interface = control->flags;
            if (socket->udp != NULL)
                udp_bind_netif(socket->udp, netif);
            else if (socket->tcp != NULL)
                tcp_bind_netif(socket->tcp, netif);
            else if (socket->raw != NULL)
                raw_bind_netif(socket->raw, netif);
            return AETHER_OK;
        }
        if (control->value == 29 || control->value == 35) {
            if (socket->protocol != AETHER_NET_UDP &&
                socket->protocol != AETHER_NET_PING)
                return AETHER_NOT_SUPPORTED;
            socket->timestamp = control->flags != 0;
            return AETHER_OK;
        }
        if (socket->raw != NULL &&
            (control->value == 0x2000bU || control->value == 0x290019U)) {
            socket->receive_errors = control->flags != 0;
            return AETHER_OK;
        }
        if (control->value == 0x20021U || control->value == 0x290012U) {
            if (control->flags > UINT8_MAX)
                return AETHER_INVALID;
            if (socket->udp != NULL)
                udp_set_multicast_ttl(socket->udp, (uint8_t)control->flags);
            else if (socket->raw != NULL)
                raw_set_multicast_ttl(socket->raw, (uint8_t)control->flags);
            else
                return AETHER_NOT_SUPPORTED;
            return AETHER_OK;
        }
        if (control->value == 6 || control->value == 0x20001U ||
            control->value == 0x20002U || control->value == 0x290010U ||
            control->value == 0x290043U) {
            struct ip_pcb *pcb = socket->udp != NULL   ? (void *)socket->udp
                                 : socket->raw != NULL ? (void *)socket->raw
                                                       : (void *)socket->tcp;
            if (pcb == NULL)
                return AETHER_NET_NOT_CONNECTED;
            if (control->value == 0x20002U || control->value == 0x290010U) {
                if (control->flags == 0 || control->flags > UINT8_MAX)
                    return AETHER_INVALID;
                pcb->ttl = (uint8_t)control->flags;
            } else if (control->value == 0x20001U ||
                       control->value == 0x290043U)
                pcb->tos = (uint8_t)control->flags;
            else if (control->flags != 0)
                ip_set_option(pcb, SOF_BROADCAST);
            else
                ip_reset_option(pcb, SOF_BROADCAST);
            return AETHER_OK;
        }
        if (control->value == 2) { /* SO_REUSEADDR */
            struct ip_pcb *pcb =
                (struct ip_pcb *)(socket->udp != NULL   ? (void *)socket->udp
                                  : socket->raw != NULL ? (void *)socket->raw
                                                        : (void *)socket->tcp);
            if (pcb == NULL)
                return AETHER_NET_NOT_CONNECTED;
            if (control->flags != 0)
                ip_set_option(pcb, SOF_REUSEADDR);
            else
                ip_reset_option(pcb, SOF_REUSEADDR);
            return AETHER_OK;
        }
        if (socket->pair != NULL)
            return AETHER_OK; /* a local pair has no stack state to tune */
        if (socket->tcp == NULL)
            return AETHER_NOT_SUPPORTED;
        if (control->value == 9) { /* SO_KEEPALIVE */
            if (control->flags != 0)
                ip_set_option(socket->tcp, SOF_KEEPALIVE);
            else
                ip_reset_option(socket->tcp, SOF_KEEPALIVE);
        } else if (control->value == 0x10001U &&
                   !socket->listening) { /* TCP_NODELAY */
            if (control->flags != 0)
                tcp_nagle_disable(socket->tcp);
            else
                tcp_nagle_enable(socket->tcp);
        } else
            return AETHER_NOT_SUPPORTED;
        return AETHER_OK;
    default:
        return AETHER_NOT_SUPPORTED;
    }
}
