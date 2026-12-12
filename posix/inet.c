#include "inet.h"
#include "credential.h"
#include "poll-state.h"
#include "sysfs.h"
#include "uevent.h"
#include "hotplug.h"
#include <aether/wireless.h>
#include <aether/ambus.h>
#include <aether/cpu.h>
#include <aether/hashmap.h>
#include <aether/format.h>
#include <aether/ipc.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct route_message {
    struct route_message *next;
    size_t length;
    uint32_t group;
    uint8_t bytes[];
};

/* The netlink receive path is backed by the route queue rather than the generic
 * pipe message queue, so it has to materialize the kernel's SCM_CREDENTIALS
 * control message itself. */
struct route_credentials {
    size_t length;
    int32_t level;
    int32_t type;
    int32_t pid;
    uint32_t uid;
    uint32_t gid;
};

static size_t route_control_align(size_t length) {
    return (length + sizeof(size_t) - 1U) & ~(sizeof(size_t) - 1U);
}
static bool append_control(uint8_t *bytes, size_t capacity, size_t *used,
                           int32_t level, int32_t type, const void *value,
                           size_t length) {
    struct {
        size_t length;
        int32_t level, type;
    } header = {sizeof(header) + length, level, type};
    size_t aligned = route_control_align(header.length);
    if (*used > capacity || aligned > capacity - *used)
        return false;
    memcpy(bytes + *used, &header, sizeof(header));
    memcpy(bytes + *used + sizeof(header), value, length);
    memset(bytes + *used + header.length, 0, aligned - header.length);
    *used += aligned;
    return true;
}
struct posix_inet_socket {
    struct posix_poll_state poll;
    struct aether_net_address peer;
    uint64_t id;
    uint32_t protocol;
    uint32_t ready;
    uint64_t read_stamp, write_stamp;
    uint32_t connection;
    uint32_t nodelay;
    bool packet_auxiliary;
    bool receive_hop_limit, receive_errors;
    uint32_t timestamp;
    int error;
    bool connecting;
    bool listening;
    bool route;
    uint32_t port;
    uint32_t groups;
    uint64_t wifi_token;
    bool open_admin;
    struct posix_inet_socket *route_next;
    size_t queued;
    struct route_message *head, *tail;
};
static struct ulock lock;
static struct posix_inet_socket *route_sockets;
static struct uhashmap sockets;
static aether_handle_t bus, management, queue, reply, session;
static bool managed_session;
struct radio_link {
    struct hotplug_device *node;
    uint32_t phy;
};
static struct radio_link radio_links[UINT8_MAX + 1U];
static uintptr_t mapping;
static uint32_t page_size;
static uint64_t next_cookie = 1, next_wifi_token = 1;
static uint64_t interfaces_refresh;
/* Links that came or went, kept for posix_inet_poll to announce: the event
 * arrives under the lock, and announcing one asks the network service. */
struct link_change {
    struct link_change *next;
    bool removed, hotplug;
    uint32_t index, size;
    char name[16];
    uint8_t message[];
};
static struct link_change *link_changes, *link_changes_tail;
static void route_notify(const uint8_t *message, uint32_t size, uint32_t group);
struct net_call {
    struct net_call *next;
    struct aether_net_control *control;
    aether_handle_t *received;
    struct posix_inet_socket *created;
    uint64_t cookie;
    int result;
    bool done;
};
static struct net_call *calls;

void posix_inet_init(aether_handle_t endpoint, aether_handle_t admin,
                     uint32_t page) {
    bus = endpoint;
    management = admin;
    page_size = page;
}
static void event(const struct aether_net_control *control) {
    struct posix_inet_socket *socket = uhashmap_get(&sockets, control->socket);
    if (socket != NULL) {
        socket->read_stamp += (control->flags & AETHER_NET_READABLE) != 0;
        socket->write_stamp += (control->flags & AETHER_NET_WRITABLE) != 0;
        socket->ready = control->flags;
        socket->connection = control->value;
        socket->error = control->status;
        posix_poll_publish(&socket->poll, socket->ready);
    }
}
static void radio_remove(size_t index) {
    struct radio_link old = radio_links[index];
    if (!old.node)
        return;
    radio_links[index] = (struct radio_link){0};
    for (size_t i = 1; i < sizeof(radio_links) / sizeof(*radio_links); ++i)
        if (radio_links[i].node == old.node)
            return;
    posix_hotplug_remove(old.node);
}

static void radio_event(const struct aether_net_control *control) {
    if (!control->socket || control->socket > UINT8_MAX)
        return;
    uint32_t index = (uint32_t)control->socket, phy = control->value;
    struct radio_link *link = &radio_links[index];
    if (control->flags && link->node && link->phy == phy)
        return;
    if (link->node && (control->flags || link->phy == phy))
        radio_remove(index);
    if (!control->flags)
        return;
    for (size_t i = 1; i < sizeof(radio_links) / sizeof(*radio_links); ++i)
        if (radio_links[i].node && radio_links[i].phy == phy) {
            *link = radio_links[i];
            return;
        }
    char label[sizeof("phy4294967295")], text[sizeof("4294967295")];
    usnprintf(label, sizeof(label), "phy%u", phy);
    usnprintf(text, sizeof(text), "%u", phy);
    const struct hotplug_attribute attrs[] = {{.name = "index", .value = text},
                                              {.name = "name", .value = label}};
    link->node = posix_hotplug_class("ieee80211", label, attrs,
                                     sizeof(attrs) / sizeof(*attrs));
    link->phy = phy;
}

static void disconnect(void) {
    managed_session = false;
    for (size_t i = 1; i < sizeof(radio_links) / sizeof(*radio_links); ++i)
        radio_remove(i);
    for (struct net_call *call = calls; call != NULL; call = call->next) {
        if (call->created != NULL) {
            (void)uhashmap_remove(&sockets, call->created->id);
            ufree(call->created);
            call->created = NULL;
            call->done = false;
        }
        if (!call->done) {
            call->result = AETHER_CLOSED;
            call->done = true;
        }
    }
    if (reply != 0) {
        const struct aether_message wake = {0};
        (void)aether_channel_send(reply, &wake);
    }
    /* Old socket IDs cannot be reused against a restarted server. */
    for (size_t i = 0; i < sockets.capacity; ++i) {
        struct posix_inet_socket *socket = sockets.entries[i].value;
        if (socket != NULL) {
            socket->id = 0;
            socket->ready = AETHER_NET_ERROR | AETHER_NET_HANGUP;
            socket->connection = 0;
            socket->error = AETHER_POSIX_CONNECTION_RESET;
            posix_poll_publish(&socket->poll, socket->ready);
        }
    }
    if (session != 0)
        (void)aether_destroy_handle(session);
    if (reply != 0)
        (void)aether_destroy_handle(reply);
    if (mapping != 0) {
        const struct aether_queue_header *header = (void *)mapping;
        (void)aether_unmap(0, mapping, header->mapping_size);
    }
    if (queue != 0)
        (void)aether_destroy_handle(queue);
    session = reply = queue = 0;
    mapping = 0;
    uhashmap_destroy(&sockets);
}
static struct posix_inet_socket *adopt(uint64_t id, uint32_t ready);

/* Apply replies before later readiness events, whichever worker receives them.
 */
static struct posix_inet_socket *
reply_state(const struct aether_net_control *control) {
    struct posix_inet_socket *socket;
    if (control->status == AETHER_OK &&
        (control->operation == AETHER_NET_CREATE ||
         control->operation == AETHER_NET_ACCEPT)) {
        socket = adopt(
            control->socket,
            control->operation == AETHER_NET_ACCEPT
                ? control->flags
                : (control->value == AETHER_NET_TCP ? 0 : AETHER_NET_WRITABLE));
        if (socket != NULL && control->operation == AETHER_NET_ACCEPT)
            socket->connection = 1;
        return socket;
    }
    socket = uhashmap_get(&sockets, control->socket);
    if (socket == NULL)
        return NULL;
    if (control->operation == AETHER_NET_CONNECT) {
        if (control->status == AETHER_BUSY) {
            socket->connecting = true;
            socket->connection = 2;
        } else if (control->status == AETHER_OK)
            socket->connection = 1;
    } else if ((control->flags & AETHER_NET_REPLY_STATE) != 0 &&
               (control->operation == AETHER_NET_SEND ||
                control->operation == AETHER_NET_RECEIVE)) {
        socket->ready = (control->flags >> AETHER_NET_STATE_SHIFT) &
                        ((1U << AETHER_NET_STATE_SHIFT) - 1U);
        posix_poll_publish(&socket->poll, socket->ready);
    } else if (control->operation == AETHER_NET_STATUS)
        socket->connection = control->value;
    if (control->status == AETHER_BUSY &&
        (control->operation == AETHER_NET_SEND ||
         control->operation == AETHER_NET_RECEIVE)) {
        socket->ready &=
            ~(control->operation == AETHER_NET_SEND ? AETHER_NET_WRITABLE
                                                    : AETHER_NET_READABLE);
        posix_poll_publish(&socket->poll, socket->ready);
    }
    return NULL;
}

static void link_event(const struct aether_net_control *control,
                       const struct aether_completion *completion,
                       aether_handle_t memory);
static int wifi_deliver(uint64_t token, uint32_t group, const void *bytes,
                        size_t length);

static void wifi_event(const struct aether_net_control *control,
                       const struct aether_completion *completion,
                       aether_handle_t memory) {
    size_t length = control->length;
    if (!memory || completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset || length != completion->length || length < 16 ||
        length > AETHER_NET_TRANSFER_MAX)
        return;
    void *bytes = umalloc(length);
    if (bytes && !aether_memory_read(memory, 0, bytes, length))
        (void)wifi_deliver(control->socket, control->value, bytes, length);
    ufree(bytes);
}

static int receive_reply(void) {
    struct aether_completion completion;
    aether_handle_t capability = 0;
    int result =
        aether_queue_receive(queue, (void *)mapping, &completion, &capability);
    if (result != AETHER_OK)
        return result;
    struct aether_net_control response;
    if (completion.control_length == sizeof(response)) {
        memcpy(&response, completion.control, sizeof(response));
        if (response.version == AETHER_NET_VERSION) {
            if (completion.cookie == 0 &&
                response.operation == AETHER_NET_EVENT && response.socket == 0)
                link_event(&response, &completion, capability);
            else if (completion.cookie == 0 &&
                     response.operation == AETHER_NET_EVENT)
                event(&response);
            else if (!completion.cookie &&
                     response.operation == AETHER_NET_WIFI_EVENT)
                wifi_event(&response, &completion, capability);
            else if (!completion.cookie && !capability &&
                     response.operation == AETHER_NET_WIFI_LINK)
                radio_event(&response);
            else
                for (struct net_call *call = calls; call != NULL;
                     call = call->next)
                    if (!call->done && call->cookie == completion.cookie &&
                        call->control->operation == response.operation) {
                        call->created = reply_state(&response);
                        *call->control = response;
                        call->result = response.status;
                        call->done = true;
                        if (call->received != NULL) {
                            *call->received = capability;
                            capability = 0;
                        }
                        break;
                    }
        }
    }
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    return AETHER_OK;
}
static int transact(aether_handle_t channel, struct aether_net_control *control,
                    aether_handle_t memory, uint64_t offset, size_t length,
                    uint32_t rights, aether_handle_t *received) {
    const struct aether_queue_header *header = (void *)mapping;
    uint64_t cookie = next_cookie++;
    if (cookie == 0)
        cookie = next_cookie++;
    struct net_call call = {.next = calls,
                            .control = control,
                            .received = received,
                            .cookie = cookie};
    calls = &call;
    bool concurrent = session != 0 && channel == session;
    struct aether_message message = {.cookie = cookie,
                                     .capability = memory,
                                     .offset = offset,
                                     .length = length,
                                     .rights = rights,
                                     .control_length = sizeof(*control)};
    memcpy(message.control, control, sizeof(*control));
    uint64_t deadline = 0;
    bool sent = false;
    while (!call.done) {
        struct aether_queue_wait wait = {queue, aether_queue_sequence(header)};
        if (!sent) {
            int result = aether_channel_send(channel, &message);
            if (result != AETHER_OK && result != AETHER_BUSY) {
                call.result = result;
                break;
            }
            sent = result == AETHER_OK;
        }
        int result;
        while ((result = receive_reply()) == AETHER_OK) {
            if (call.done)
                break;
        }
        if (call.done)
            break;
        if (result != AETHER_BUSY) {
            call.result = result;
            break;
        }
        if (concurrent)
            ulock_unlock(&lock);
        /* The reply is written into a page this side has mapped, so it is
         * looked at rather than waited for: a look costs nothing, where a
         * sleep costs a system call to wake and another to be woken. */
        unsigned int spins = aether_online_cpus() > 1 ? AETHER_IPC_SPIN : 0;
        for (unsigned int spin = 0; spin < spins; ++spin) {
            if (aether_queue_sequence(header) != wait.sequence)
                break;
            aether_cpu_relax();
        }
        if (aether_queue_sequence(header) != wait.sequence) {
            if (concurrent)
                ulock_lock(&lock);
            continue;
        }
        if (deadline == 0)
            deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                       UINT64_C(5000000000);
        result = aether_wait_queues(&wait, 1, deadline);
        if (concurrent)
            ulock_lock(&lock);
        if (!call.done && result != AETHER_OK && result != AETHER_INTERRUPTED) {
            call.result = result;
            break;
        }
    }
    struct net_call **link = &calls;
    while (*link != &call)
        link = &(*link)->next;
    *link = call.next;
    return call.result;
}
static int connect_service_timeout(uint64_t timeout) {
    if (session != 0)
        return AETHER_OK;
    int64_t endpoint = AETHER_NOT_FOUND;
    if (management)
        endpoint = ambus_resolve(
            management, AETHER_NET_POSIX_SERVICE,
            timeout < UINT64_C(20000000) ? timeout : UINT64_C(20000000));
    bool managed = endpoint >= 0;
    if (!managed)
        endpoint = ambus_resolve(bus, "net/0", timeout);
    if (endpoint < 0)
        return (int)endpoint;
    int result;
    int64_t handle = aether_queue_create(256);
    if (handle < 0) {
        result = (int)handle;
        goto done;
    }
    queue = (aether_handle_t)handle;
    handle = aether_queue_map(queue, 0, 0);
    if (handle < 0) {
        result = (int)handle;
        goto fail;
    }
    mapping = (uintptr_t)handle;
    handle = aether_channel_create(queue);
    if (handle < 0) {
        result = (int)handle;
        goto fail;
    }
    reply = (aether_handle_t)handle;
    struct aether_net_control control = {.version = AETHER_NET_VERSION,
                                         .operation = AETHER_NET_HELLO};
    result = transact((aether_handle_t)endpoint, &control, reply, 0, 0,
                      AMBUS_CHANNEL_RIGHTS, &session);
    if (result == AETHER_OK && session == 0)
        result = AETHER_INVALID;
    if (result == AETHER_OK) {
        managed_session = managed;
        goto done;
    }
fail:
    disconnect();
done:
    (void)aether_destroy_handle((aether_handle_t)endpoint);
    return result;
}
static int connect_service(void) {
    return connect_service_timeout(UINT64_C(1000000000));
}
static int request_at(struct posix_inet_socket *socket,
                      struct aether_net_control *control,
                      aether_handle_t memory, uint64_t offset, size_t length,
                      uint32_t rights) {
    if (socket != NULL && socket->id == 0)
        return AETHER_POSIX_CONNECTION_RESET;
    control->version = AETHER_NET_VERSION;
    if (socket != NULL)
        control->socket = socket->id;
    int result =
        transact(session, control, memory, offset, length, rights, NULL);
    if (result == AETHER_TIMED_OUT || result == AETHER_BAD_HANDLE ||
        result == AETHER_CLOSED) {
        if (aether_channel_status(session) != AETHER_OK ||
            result == AETHER_TIMED_OUT)
            disconnect();
    }
    return result;
}
static int request(struct posix_inet_socket *socket,
                   struct aether_net_control *control, aether_handle_t memory,
                   size_t length, uint32_t rights) {
    return request_at(socket, control, memory, 0, length, rights);
}

int posix_inet_send_memory(struct posix_socket *socket, aether_handle_t memory,
                           uint64_t offset, size_t count, size_t *actual) {
    struct aether_net_control control = {.operation = AETHER_NET_SEND,
                                         .length = (uint32_t)count};
    ulock_lock(&lock);
    int result = request_at(socket->inet, &control, memory, offset, count,
                            AETHER_RIGHT_READ | AETHER_RIGHT_MAP |
                                AETHER_RIGHT_TRANSFER);
    ulock_unlock(&lock);
    if (result == AETHER_OK)
        *actual = control.length;
    return result;
}
static struct posix_inet_socket *adopt(uint64_t id, uint32_t ready) {
    struct posix_inet_socket *inet = ucalloc(1, sizeof(*inet));
    if (inet == NULL)
        return NULL;
    inet->id = id;
    inet->ready = ready;
    posix_poll_publish(&inet->poll, ready);
    if (!uhashmap_put(&sockets, id, inet)) {
        ufree(inet);
        return NULL;
    }
    return inet;
}

/* Device discovery uses a short lived snapshot, avoiding an IPC round trip for
 * every sysfs attribute. */
size_t posix_inet_interfaces(struct aether_net_interface **interfaces) {
    static struct aether_net_interface *snapshot;
    static size_t count;
    ulock_lock(&lock);
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now >= interfaces_refresh) {
        interfaces_refresh = now + UINT64_C(250000000);
        struct aether_net_control control = {.operation =
                                                 AETHER_NET_INTERFACES};
        int result = connect_service_timeout(UINT64_C(10000000));
        if (result == AETHER_OK)
            result = request(NULL, &control, 0, 0, 0);
        if (result != AETHER_OK)
            interfaces_refresh = now + UINT64_C(1000000000);
        size_t needed = control.length;
        if (result == AETHER_OK && needed != 0 &&
            needed <= AETHER_NET_TRANSFER_MAX &&
            needed % sizeof(*snapshot) == 0) {
            size_t size = (needed + page_size - 1U) & ~((size_t)page_size - 1U);
            int64_t memory = aether_memory_create(size, AETHER_PROT_READ |
                                                            AETHER_PROT_WRITE);
            int64_t window =
                memory < 0
                    ? memory
                    : aether_map_any(0, (aether_handle_t)memory, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (window >= 0) {
                result = request(
                    NULL, &control, (aether_handle_t)memory, needed,
                    AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP);
                if (result == AETHER_OK && control.length <= needed) {
                    struct aether_net_interface *replacement =
                        umalloc(control.length);
                    if (replacement != NULL) {
                        memcpy(replacement, (void *)(uintptr_t)window,
                               control.length);
                        ufree(snapshot);
                        snapshot = replacement;
                        count = control.length / sizeof(*snapshot);
                    }
                }
                (void)aether_unmap(0, (uintptr_t)window, size);
            }
            if (memory >= 0)
                (void)aether_destroy_handle((aether_handle_t)memory);
        }
    }
    /* Refresh may run on another worker after unlocking. Never expose the
     * cache's allocation to a caller that can outlive this lock. */
    *interfaces = count != 0 ? umalloc(count * sizeof(*snapshot)) : NULL;
    size_t copied = *interfaces != NULL ? count : 0;
    if (copied != 0)
        memcpy(*interfaces, snapshot, copied * sizeof(*snapshot));
    ulock_unlock(&lock);
    return copied;
}

int posix_inet_ioctl(struct posix_socket *socket, uint64_t request_code,
                     void *bytes, size_t size, size_t *actual) {
    if (request_code == 0x541bU) {
        if (size != sizeof(int32_t))
            return AETHER_INVALID;
        struct aether_net_control control = {.operation = AETHER_NET_PENDING};
        ulock_lock(&lock);
        int result = AETHER_OK;
        if (socket->inet->route)
            control.length = socket->inet->head != NULL
                                 ? (uint32_t)socket->inet->head->length
                                 : 0;
        else
            result = request(socket->inet, &control, 0, 0, 0);
        ulock_unlock(&lock);
        if (result == AETHER_OK) {
            *(int32_t *)bytes = (int32_t)control.length;
            *actual = sizeof(int32_t);
        }
        return result;
    }
    if (size != 40)
        return AETHER_INVALID;
    struct aether_net_interface *interfaces;
    size_t count = posix_inet_interfaces(&interfaces);
    struct aether_net_interface iface = {0};
    uint32_t index = 0;
    if (request_code == 0x8910)
        memcpy(&index, (uint8_t *)bytes + 16, sizeof(index));
    for (size_t i = 0; i < count; ++i) {
        size_t length = strlen(interfaces[i].name);
        if ((request_code == 0x8910 && interfaces[i].index == index) ||
            (request_code != 0x8910 && length < 16 &&
             memcmp(bytes, interfaces[i].name, length + 1) == 0)) {
            iface = interfaces[i];
            break;
        }
    }
    ufree(interfaces);
    if (iface.index == 0)
        return AETHER_NOT_FOUND;
    uint8_t *value = (uint8_t *)bytes + 16;
    if (request_code == 0x8914U) { /* SIOCSIFFLAGS */
        uint16_t flags;
        memcpy(&flags, value, sizeof(flags));
        /* Other writable Linux flags require explicit backend support. */
        if (flags & (0x4U | 0x20U | 0x80U | 0x100U | 0x200U))
            return AETHER_NOT_SUPPORTED;
        struct aether_net_control control = {.operation =
                                                 AETHER_NET_SET_LINK_UP,
                                             .value = iface.index,
                                             .flags = flags & 1U};
        ulock_lock(&lock);
        int result = request(NULL, &control, 0, 0, 0);
        if (!result)
            interfaces_refresh = 0;
        ulock_unlock(&lock);
        *actual = size;
        return result;
    }
    memset(value, 0, 24);
    uint32_t number;
    switch (request_code) {
    case 0x8910:
        memset(bytes, 0, 16);
        memcpy(bytes, iface.name, strlen(iface.name));
        break;
    case 0x8933:
        memcpy(value, &iface.index, 4);
        break;
    case 0x8921:
        memcpy(value, &iface.mtu, 4);
        break;
    case 0x8913:
        number = (iface.name[0] == 'l' ? 8U : 0x1002U) |
                 ((iface.flags & 1U) != 0 ? 1U : 0U) |
                 ((iface.flags & 2U) != 0 ? 0x40U : 0U);
        value[0] = (uint8_t)number;
        value[1] = (uint8_t)(number >> 8);
        break;
    case 0x8927:
        value[0] = iface.name[0] == 'l' ? 4U : 1U;
        value[1] = iface.name[0] == 'l' ? 3U : 0U;
        memcpy(value + 2, iface.mac, 6);
        break;
    case 0x8915:
    case 0x891b:
    case 0x8919:
        value[0] = 2;
        number =
            request_code == 0x8915
                ? iface.address
                : (request_code == 0x891b ? iface.netmask
                                          : iface.address | ~iface.netmask);
        memcpy(value + 4, &number, 4);
        break;
    default:
        return AETHER_POSIX_NOT_TERMINAL;
    }
    *actual = 40;
    return AETHER_OK;
}

int posix_inet_open(struct posix_socket *socket,
                    const struct posix_process *process) {
    ulock_lock(&lock);
    int result = connect_service();
    struct aether_net_control control = {
        .operation = AETHER_NET_CREATE,
        .address.family = (uint16_t)socket->domain,
        .value = socket->domain == 17 ? (socket->type == POSIX_SOCKET_RAW
                                             ? AETHER_NET_PACKET_RAW
                                             : AETHER_NET_PACKET_DGRAM)
                 : ((socket->domain == 2 && socket->protocol == 1) ||
                    (socket->domain == 10 && socket->protocol == 58))
                     ? AETHER_NET_PING
                     : (socket->type == POSIX_SOCKET_STREAM ? AETHER_NET_TCP
                                                            : AETHER_NET_UDP),
        .flags = socket->protocol};
    if (result == AETHER_OK && socket->domain == 16) {
        socket->inet = ucalloc(1, sizeof(*socket->inet));
        if (socket->inet == NULL)
            result = AETHER_NO_MEMORY;
        else {
            socket->inet->protocol = socket->protocol;
            if (socket->protocol == 16) {
                if (!next_wifi_token) {
                    ufree(socket->inet);
                    socket->inet = NULL;
                    ulock_unlock(&lock);
                    return AETHER_LIMIT;
                }
                socket->inet->wifi_token = next_wifi_token++;
                socket->inet->open_admin =
                    posix_capable(process, AETHER_POSIX_CAP_NET_ADMIN);
            }
            socket->inet->route = true;
            socket->inet->route_next = route_sockets;
            route_sockets = socket->inet;
            socket->inet->ready = AETHER_NET_WRITABLE;
            posix_poll_publish(&socket->inet->poll, socket->inet->ready);
        }
        ulock_unlock(&lock);
        return result;
    }
    if (result == AETHER_OK)
        result = request(NULL, &control, 0, 0, 0);
    if (result == AETHER_OK) {
        socket->inet = uhashmap_get(&sockets, control.socket);
        if (socket->inet == NULL) {
            control.operation = AETHER_NET_CLOSE;
            control.status = 0;
            (void)request(NULL, &control, 0, 0, 0);
            result = AETHER_NO_MEMORY;
        }
    }
    ulock_unlock(&lock);
    return result;
}
/* Linux sockaddr layouts are preserved on the POSIX boundary. */
static int decode(const struct posix_socket *socket, const void *bytes,
                  size_t size, struct aether_net_address *out) {
    uint16_t family;
    if (size < 2)
        return AETHER_INVALID;
    memcpy(&family, bytes, 2);
    if (family != socket->domain ||
        size < (family == 17 ? 20U : (family == 2 ? 16U : 28U)))
        return AETHER_INVALID;
    memset(out, 0, sizeof(*out));
    out->family = family;
    memcpy(&out->port, (const uint8_t *)bytes + 2, 2);
    memcpy(out->bytes, (const uint8_t *)bytes + (family == 2 ? 4U : 8U),
           family == 17 ? 12U : (family == 2 ? 4U : 16U));
    if (family == 10)
        memcpy(&out->scope, (const uint8_t *)bytes + 24, 4);
    if (family == 17) {
        memcpy(&out->scope, (const uint8_t *)bytes + 4, 4);
        memcpy(out->bytes, (const uint8_t *)bytes + 8, 12);
    }
    return AETHER_OK;
}
static size_t encode(const struct aether_net_address *address, void *bytes) {
    size_t length =
        address->family == 17 ? 20U : (address->family == 2 ? 16U : 28U);
    memset(bytes, 0, length);
    memcpy(bytes, &address->family, 2);
    memcpy((uint8_t *)bytes + 2, &address->port, 2);
    memcpy((uint8_t *)bytes + (address->family == 2 ? 4U : 8U), address->bytes,
           address->family == 17 ? 12U : (address->family == 2 ? 4U : 16U));
    if (address->family == 10)
        memcpy((uint8_t *)bytes + 24, &address->scope, 4);
    if (address->family == 17) {
        memcpy((uint8_t *)bytes + 4, &address->scope, 4);
        memcpy((uint8_t *)bytes + 8, address->bytes, 12);
    }
    return length;
}
/* Port IDs are unique per protocol, even when an application opens several
 * netlink sockets before calling bind. IPC routing uses the socket lifetime. */
static int netlink_port(struct posix_inet_socket *s, uint32_t wanted,
                        uint32_t pid) {
    if (s->port)
        return !wanted || s->port == wanted ? AETHER_OK : AETHER_INVALID;
    static uint32_t next = UINT32_MAX;
    uint32_t port = wanted ? wanted : pid;
    if (!port)
        port = 1;
    uint32_t first = next;
    for (;;) {
        struct posix_inet_socket *other = route_sockets;
        while (other && (other->protocol != s->protocol || other->port != port))
            other = other->route_next;
        if (!other) {
            s->port = port;
            return AETHER_OK;
        }
        if (wanted)
            return AETHER_POSIX_ADDRESS_IN_USE;
        port = next--;
        if (!next)
            next = UINT32_MAX;
        if (next == first)
            return AETHER_NO_SPACE;
    }
}
int posix_inet_bind(struct posix_socket *socket, struct posix_process *process,
                    const void *address, size_t length) {
    if (socket->inet->route) {
        uint16_t family;
        uint32_t port, groups;
        if (length < 12)
            return AETHER_INVALID;
        memcpy(&family, address, 2);
        memcpy(&port, (const uint8_t *)address + 4, 4);
        memcpy(&groups, (const uint8_t *)address + 8, 4);
        if (family != 16)
            return AETHER_INVALID;
        ulock_lock(&lock);
        int r = netlink_port(socket->inet, port, process->pid);
        if (!r)
            socket->inet->groups = groups;
        ulock_unlock(&lock);
        return r;
    }
    struct aether_net_control control = {.operation = AETHER_NET_BIND};
    int result = decode(socket, address, length, &control.address);
    if (result != AETHER_OK)
        return result;
    uint16_t port =
        (uint16_t)((control.address.port >> 8) | (control.address.port << 8));
    if (socket->domain != 17 && port != 0 && port < 1024 &&
        !posix_capable(process, AETHER_POSIX_CAP_NET_BIND_SERVICE))
        return AETHER_POSIX_ACCESS;
    ulock_lock(&lock);
    result = request(socket->inet, &control, 0, 0, 0);
    ulock_unlock(&lock);
    return result;
}
int posix_inet_connect(struct posix_socket *socket, const void *address,
                       size_t length, struct posix_process *process,
                       uint32_t descriptor) {
    if (socket->inet->route) {
        struct {
            uint16_t family, padding;
            uint32_t port, groups;
        } dest;
        if (length < sizeof(dest))
            return AETHER_INVALID;
        memcpy(&dest, address, sizeof(dest));
        if (dest.family != 16 || dest.port || dest.groups)
            return AETHER_NOT_SUPPORTED;
        ulock_lock(&lock);
        int r = netlink_port(socket->inet, 0, process->pid);
        ulock_unlock(&lock);
        return r;
    }
    struct aether_net_control control = {.operation = AETHER_NET_CONNECT};
    int result = decode(socket, address, length, &control.address);
    if (result != AETHER_OK)
        return result;
    ulock_lock(&lock);
    struct posix_inet_socket *inet = socket->inet;
    if (inet->connecting) {
        while (receive_reply() == AETHER_OK)
            ;
        result = inet->error != 0        ? inet->error
                 : inet->connection == 1 ? AETHER_OK
                                         : AETHER_BUSY;
    } else {
        result = request(inet, &control, 0, 0, 0);
    }
    ulock_unlock(&lock);
    if (result == AETHER_BUSY &&
        (process->descriptors[descriptor].description->status &
         AETHER_POSIX_NONBLOCK) != 0)
        return AETHER_POSIX_IN_PROGRESS;
    return result;
}
int posix_inet_listen(struct posix_socket *socket, uint32_t backlog,
                      const struct posix_process *process) {
    (void)process;
    if (socket->inet->route)
        return AETHER_NOT_SUPPORTED;
    struct aether_net_control control = {.operation = AETHER_NET_LISTEN,
                                         .value = backlog};
    ulock_lock(&lock);
    int result = request(socket->inet, &control, 0, 0, 0);
    if (result == AETHER_OK)
        socket->inet->listening = true;
    ulock_unlock(&lock);
    return result;
}
int posix_inet_accept(struct posix_socket *socket,
                      struct posix_process *process, uint32_t status,
                      uint32_t flags, uint32_t *descriptor, uint32_t *peer) {
    if (socket->inet->route)
        return AETHER_NOT_SUPPORTED;
    struct aether_net_control control = {.operation = AETHER_NET_ACCEPT};
    struct posix_socket shape = *socket;
    ulock_lock(&lock);
    int result = request(socket->inet, &control, 0, 0, 0);
    if (result == AETHER_OK) {
        shape.inet = uhashmap_get(&sockets, control.socket);
        if (shape.inet == NULL) {
            control.operation = AETHER_NET_CLOSE;
            (void)request(NULL, &control, 0, 0, 0);
            result = AETHER_NO_MEMORY;
        } else
            shape.inet->peer = control.address;
    }
    ulock_unlock(&lock);
    if (result != AETHER_OK)
        return result;
    result = posix_install_socket(
        process, (UINT64_C(1) << 62) | shape.inet->id,
        status | AETHER_POSIX_READ | AETHER_POSIX_WRITE, flags, &shape);
    if (result < 0) {
        posix_inet_close(&shape);
        return result;
    }
    *descriptor = (uint32_t)result;
    *peer = 0;
    return AETHER_OK;
}
int posix_inet_address(const struct posix_socket *socket, bool peer,
                       void *address, size_t capacity, size_t *length,
                       bool *structured) {
    if (socket->inet->route) {
        struct {
            uint16_t family, padding;
            uint32_t port, groups;
        } named = {16, 0, 0, 0};
        ulock_lock(&lock);
        if (!peer)
            named.port = socket->inet->port;
        if (!peer)
            named.groups = socket->inet->groups;
        ulock_unlock(&lock);
        memcpy(address, &named,
               capacity < sizeof(named) ? capacity : sizeof(named));
        *length = sizeof(named);
        *structured = true;
        return AETHER_OK;
    }
    struct aether_net_control control = {.operation = AETHER_NET_ADDRESS,
                                         .value = peer};
    ulock_lock(&lock);
    while (session != 0 && receive_reply() == AETHER_OK) {
    }
    int result;
    if (peer && socket->inet->peer.family != 0 &&
        socket->inet->connection == 1) {
        control.address = socket->inet->peer;
        result = AETHER_OK;
    } else
        result = request(socket->inet, &control, 0, 0, 0);
    ulock_unlock(&lock);
    if (result != AETHER_OK)
        return result;
    uint8_t bytes[28];
    size_t size = encode(&control.address, bytes);
    memcpy(address, bytes, capacity < size ? capacity : size);
    *length = size;
    *structured = true;
    return AETHER_OK;
}
int posix_inet_shutdown(struct posix_socket *socket, uint32_t how) {
    if (socket->inet->route)
        return AETHER_NOT_SUPPORTED;
    struct aether_net_control control = {.operation = AETHER_NET_SHUTDOWN,
                                         .value = how};
    ulock_lock(&lock);
    int result = request(socket->inet, &control, 0, 0, 0);
    ulock_unlock(&lock);
    return result;
}
void posix_inet_close(struct posix_socket *socket) {
    if (socket->inet == NULL)
        return;
    ulock_lock(&lock);
    struct aether_net_control control = {.operation = AETHER_NET_CLOSE};
    if (socket->inet->route) {
        struct posix_inet_socket **link = &route_sockets;
        while (*link != NULL && *link != socket->inet)
            link = &(*link)->route_next;
        if (*link != NULL)
            *link = socket->inet->route_next;
        if (managed_session && socket->inet->wifi_token) {
            struct aether_net_control wifi = {
                .operation = AETHER_NET_WIFI_CLOSE,
                .socket = socket->inet->wifi_token};
            (void)request(NULL, &wifi, 0, 0, 0);
        }
    }
    if (socket->inet->id != 0) {
        (void)request(socket->inet, &control, 0, 0, 0);
        (void)uhashmap_remove(&sockets, socket->inet->id);
    }
    while (socket->inet->head != NULL) {
        struct route_message *message = socket->inet->head;
        socket->inet->head = message->next;
        ufree(message);
    }
    posix_poll_dispose(&socket->inet->poll);
    ufree(socket->inet);
    socket->inet = NULL;
    ulock_unlock(&lock);
}
uint32_t posix_inet_events(const struct posix_socket *socket) {
    ulock_lock(&lock);
    uint32_t ready = socket->inet->ready;
    ulock_unlock(&lock);
    return ready;
}
/* The readiness of a socket, read without the lock.
 *
 * The lock is held across a request to the network server, which is where the
 * time goes, and a question about readiness must not queue behind it: a wait
 * on a hundred sockets would otherwise wait for a hundred requests to finish.
 * The field is one word, so a reader sees one value or the other, and a
 * change it misses is one the generation beside it says about. */
uint32_t posix_inet_ready_events(const struct posix_socket *socket) {
    return __atomic_load_n(&socket->inet->ready, __ATOMIC_RELAXED);
}
void posix_inet_stamp(const struct posix_socket *socket, uint64_t *reading,
                      uint64_t *writing) {
    ulock_lock(&lock);
    *reading = socket->inet->read_stamp;
    *writing = socket->inet->write_stamp;
    ulock_unlock(&lock);
}
struct posix_poll_state *posix_inet_poll_source(struct posix_socket *socket) {
    return &socket->inet->poll;
}

int posix_inet_poll_state(struct posix_socket *socket,
                          struct posix_process *process,
                          struct aether_posix_control *control) {
    ulock_lock(&lock);
    int result = posix_poll_map(&socket->inet->poll, process, control,
                                page_size, socket->inet->ready);
    ulock_unlock(&lock);
    return result;
}
bool posix_inet_ready(const struct posix_socket *socket, bool writing) {
    uint32_t ready = posix_inet_ready_events(socket);
    return (ready & (writing ? AETHER_NET_WRITABLE : AETHER_NET_READABLE)) !=
               0 ||
           (ready & (AETHER_NET_ERROR | AETHER_NET_HANGUP)) != 0;
}
bool posix_inet_pending(const struct posix_socket *socket) {
    return posix_inet_ready(socket, false);
}
bool posix_inet_connect_ready(const struct posix_socket *socket) {
    ulock_lock(&lock);
    bool ready = socket->inet->connection != 2 || socket->inet->error != 0;
    ulock_unlock(&lock);
    return ready;
}
bool posix_inet_watching(void) { return mapping != 0; }
void posix_inet_observe(struct aether_queue_wait *wait) {
    ulock_lock(&lock);
    const struct aether_queue_header *header = (void *)mapping;
    *wait = (struct aether_queue_wait){
        queue, header != NULL ? aether_queue_sequence(header) : 0};
    ulock_unlock(&lock);
}
int64_t posix_inet_wifi_register(uint64_t owner, aether_handle_t requests) {
    ulock_lock(&lock);
    int result = connect_service();
    aether_handle_t channel = 0;
    if (!result && !managed_session)
        result = AETHER_NOT_SUPPORTED;
    if (!result) {
        struct aether_net_control control = {.version = AETHER_NET_VERSION,
                                             .operation =
                                                 AETHER_NET_WIFI_REGISTER,
                                             .socket = owner};
        result = transact(session, &control, requests, 0, 0, AETHER_RIGHT_WRITE,
                          &channel);
    }
    ulock_unlock(&lock);
    return result ? result : channel ? (int64_t)channel : AETHER_INVALID;
}
bool posix_inet_wifi_phy(uint32_t index, uint32_t *phy) {
    if (!index || index > UINT8_MAX)
        return false;
    ulock_lock(&lock);
    bool found = radio_links[index].node != NULL;
    if (found)
        *phy = radio_links[index].phy;
    ulock_unlock(&lock);
    return found;
}
bool posix_inet_poll(void) {
    if (!ulock_try(&lock))
        return false;
    bool work = false;
    if (mapping != 0) {
        if (aether_channel_status(session) != AETHER_OK) {
            disconnect();
            work = true;
        } else {
            unsigned budget = 256;
            while (budget-- != 0 && receive_reply() == AETHER_OK)
                work = true;
        }
    }
    struct link_change *changes = link_changes;
    link_changes = link_changes_tail = NULL;
    ulock_unlock(&lock);
    while (changes) {
        struct link_change *next = changes->next;
        /* NetworkManager reads sysfs while handling RTM_NEWLINK and caches
         * the device type. Publish the class entry before waking its socket. */
        if (changes->hotplug)
            posix_uevent_link(changes->removed, changes->index, changes->name);
        ulock_lock(&lock);
        route_notify(changes->message, changes->size, 1);
        ulock_unlock(&lock);
        ufree(changes);
        changes = next;
        work = true;
    }
    return work;
}
/* Route queries are control traffic, so they own a reply buffer. Application
   packet data continues to use the caller's capability directly. */
static int route_enqueue(struct posix_inet_socket *socket, const void *bytes,
                         size_t length) {
    if (length > 256U * 1024U - socket->queued)
        return AETHER_NO_SPACE;
    struct route_message *message = umalloc(sizeof(*message) + length);
    if (message == NULL)
        return AETHER_NO_MEMORY;
    message->next = NULL;
    message->length = length;
    message->group = 0;
    memcpy(message->bytes, bytes, length);
    if (socket->tail != NULL)
        socket->tail->next = message;
    else
        socket->head = message;
    socket->tail = message;
    socket->queued += length;
    socket->ready |= AETHER_NET_READABLE;
    posix_poll_publish(&socket->poll, socket->ready);
    return AETHER_OK;
}

static int wifi_deliver(uint64_t token, uint32_t group, const void *bytes,
                        size_t length) {
    if (group > 32)
        return AETHER_INVALID;
    uint32_t mask = group ? 1U << (group - 1) : 0;
    int result = AETHER_OK;
    for (struct posix_inet_socket *s = route_sockets; s; s = s->route_next) {
        if (s->protocol != 16 ||
            (group ? !(s->groups & mask) : s->wifi_token != token))
            continue;
        int r = route_enqueue(s, bytes, length);
        if (!r) {
            s->tail->group = mask;
            s->read_stamp++;
        } else {
            s->error = r;
            s->ready |= AETHER_NET_ERROR;
            posix_poll_publish(&s->poll, s->ready);
            result = r;
        }
    }
    return result;
}

/* The rtnetlink group a sequence-zero notification goes to, or 0. */
static uint32_t route_group(const uint8_t *message, uint32_t size) {
    uint16_t type;
    memcpy(&type, message + 4, 2);
    bool inet6 = size > 16 && message[16] == 10;
    switch (type) {
    case 16: /* RTM_NEWLINK */
    case 17: /* RTM_DELLINK */
        return 1;
    case 20: /* RTM_NEWADDR */
    case 21: /* RTM_DELADDR */
        return inet6 ? 9U : 5U;
    case 24: /* RTM_NEWROUTE */
    case 25: /* RTM_DELROUTE */
        return inet6 ? 11U : 7U;
    default:
        return 0;
    }
}

static void route_notify(const uint8_t *message, uint32_t size,
                         uint32_t group) {
    uint32_t mask = 1U << (group - 1U);
    for (struct posix_inet_socket *socket = route_sockets; socket != NULL;
         socket = socket->route_next)
        if (socket->protocol == 0 && (socket->groups & mask) != 0) {
            int result = route_enqueue(socket, message, size);
            if (result != AETHER_OK) {
                socket->error = result;
                socket->ready |= AETHER_NET_ERROR;
                posix_poll_publish(&socket->poll, socket->ready);
            }
        }
}

static int route_response(struct posix_inet_socket *sender,
                          const uint8_t *bytes, size_t length, bool mutating) {
    if (!mutating)
        return route_enqueue(sender, bytes, length);
    for (size_t offset = 0; offset < length;) {
        if (length - offset < 16)
            return AETHER_INVALID;
        uint32_t size, sequence;
        memcpy(&size, bytes + offset, 4);
        memcpy(&sequence, bytes + offset + 8, 4);
        if (size < 16 || size > length - offset)
            return AETHER_INVALID;
        uint32_t group = route_group(bytes + offset, size);
        if (sequence == 0 && sender->protocol == 0 && group != 0) {
            route_notify(bytes + offset, size, group);
        } else {
            int result = route_enqueue(sender, bytes + offset, size);
            if (result != AETHER_OK)
                return result;
        }
        offset += (size + 3U) & ~(size_t)3U;
    }
    return AETHER_OK;
}

/* Keep link notifications ordered while sysfs is updated outside the lock. */
static void queue_link_change(const uint8_t *message, uint32_t size) {
    uint16_t type;
    uint32_t index, change;
    memcpy(&type, message + 4, sizeof(type));
    if ((type != 16 && type != 17) || size < 32) /* RTM_NEWLINK, DELLINK */
        return;
    memcpy(&index, message + 20, sizeof(index));
    memcpy(&change, message + 28, sizeof(change));
    interfaces_refresh = 0;
    struct link_change entry = {.removed = type == 17,
                                .index = index,
                                .hotplug = type == 17 || change == 0xffffffffU,
                                .size = size};
    if (entry.hotplug)
        posix_sysfs_network_changed();
    for (uint32_t offset = 32; offset + 4U <= size;) {
        uint16_t length, kind;
        memcpy(&length, message + offset, sizeof(length));
        memcpy(&kind, message + offset + 2, sizeof(kind));
        if (length < 4 || length > size - offset)
            break;
        if (kind == 3) { /* IFLA_IFNAME */
            size_t name = length - 4U < sizeof(entry.name) - 1U
                              ? length - 4U
                              : sizeof(entry.name) - 1U;
            memcpy(entry.name, message + offset + 4, name);
        }
        offset += (length + 3U) & ~3U;
    }
    if (entry.name[0] == 0)
        return;
    struct link_change *event = umalloc(sizeof(*event) + size);
    if (!event)
        return;
    *event = entry;
    memcpy(event->message, message, size);
    if (link_changes_tail)
        link_changes_tail->next = event;
    else
        link_changes = event;
    link_changes_tail = event;
}

/* The network service announces interfaces coming and going in an event for
 * socket 0, its rtnetlink messages in the memory it carries. */
static void link_event(const struct aether_net_control *control,
                       const struct aether_completion *completion,
                       aether_handle_t memory) {
    size_t length = control->length;
    if (memory == 0 || completion->flags != AETHER_COMPLETION_MEMORY ||
        length < 16 || length > completion->length || length > 4096)
        return;
    uint8_t *bytes = umalloc(length);
    if (bytes == NULL)
        return;
    if (aether_memory_read(memory, completion->offset, bytes, length) ==
        AETHER_OK)
        for (size_t offset = 0; length - offset >= 16;) {
            uint32_t size;
            memcpy(&size, bytes + offset, 4);
            if (size < 16 || size > length - offset)
                break;
            uint32_t group = route_group(bytes + offset, size);
            if (group == 1)
                queue_link_change(bytes + offset, size);
            else if (group != 0)
                route_notify(bytes + offset, size, group);
            offset += (size + 3U) & ~(size_t)3U;
            if (offset > length)
                break;
        }
    ufree(bytes);
}

static int route_message(struct posix_inet_socket *socket,
                         struct aether_posix_control *control, uintptr_t window,
                         size_t capacity, size_t payload, size_t address_length,
                         bool send, bool peek, bool admin) {
    if (send) {
        if (address_length != 0) {
            if (address_length != 12)
                return AETHER_INVALID;
            uint16_t family;
            uint32_t port, groups;
            memcpy(&family, (uint8_t *)window + payload, 2);
            memcpy(&port, (uint8_t *)window + payload + 4, 4);
            memcpy(&groups, (uint8_t *)window + payload + 8, 4);
            if (family != 16 || port != 0 || groups != 0)
                return AETHER_POSIX_PERMISSION;
        }
        if (payload < 16 || payload > AETHER_NET_TRANSFER_MAX)
            return AETHER_INVALID;
        if (socket->queued > 256U * 1024U - AETHER_NET_TRANSFER_MAX)
            return AETHER_BUSY;
        int result = connect_service();
        if (result != AETHER_OK)
            return result;
        size_t size = (AETHER_NET_TRANSFER_MAX + page_size - 1U) &
                      ~((size_t)page_size - 1U);
        int64_t memory =
            aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0)
            return (int)memory;
        int64_t mapped = aether_map_any(0, (aether_handle_t)memory, 0, size,
                                        AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (mapped < 0) {
            (void)aether_destroy_handle((aether_handle_t)memory);
            return (int)mapped;
        }
        bool mutating = false;
        for (size_t offset = 0; offset + 16U <= payload;) {
            uint32_t length;
            uint16_t type;
            memcpy(&length, (const uint8_t *)window + offset, 4);
            memcpy(&type, (const uint8_t *)window + offset + 4, 2);
            if (length < 16 || length > payload - offset)
                break;
            if (type == 16 || type == 19 || type == 20 || type == 21 ||
                type == 24 || type == 25)
                mutating = true;
            offset += (length + 3U) & ~(size_t)3U;
        }
        memcpy((void *)(uintptr_t)mapped, (void *)window, payload);
        uint32_t caps = (admin ? AETHER_WIFI_SEND_ADMIN : 0U) |
                        (socket->open_admin ? AETHER_WIFI_OPEN_ADMIN : 0U);
        struct aether_net_control net = {
            .operation = AETHER_NET_ROUTING,
            .socket = socket->wifi_token,
            .flags = socket->protocol | (socket->wifi_token ? caps << 8 : 0),
            .value = (uint32_t)payload,
            .reserved = socket->port};
        result = request(
            NULL, &net, (aether_handle_t)memory, AETHER_NET_TRANSFER_MAX,
            AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP);
        if (result == AETHER_OK && net.length > AETHER_NET_TRANSFER_MAX)
            result = AETHER_INVALID;
        if (result == AETHER_OK && net.length != 0)
            result = route_response(socket, (const void *)(uintptr_t)mapped,
                                    net.length, mutating);
        (void)aether_unmap(0, (uint64_t)mapped, size);
        (void)aether_destroy_handle((aether_handle_t)memory);
        if (result == AETHER_OK)
            control->arguments[0] = payload;
        return result;
    }
    if (socket->head == NULL)
        return AETHER_BUSY;
    struct route_message *message = socket->head;
    size_t take = message->length < payload ? message->length : payload;
    memcpy((void *)window, message->bytes, take);
    memset(control->arguments, 0, sizeof(control->arguments));
    control->arguments[0] = message->length;
    control->arguments[3] =
        take < message->length ? AETHER_POSIX_MESSAGE_PAYLOAD_TRUNCATED : 0U;
    control->arguments[0] = take;
    if (capacity >= payload + AETHER_POSIX_MESSAGE_SOURCE_MAX) {
        control->arguments[3] |= AETHER_POSIX_MESSAGE_ADDRESS;
        control->arguments[5] = 12;
        control->arguments[0] = message->length;
    }
    struct {
        uint16_t family, pad;
        uint32_t pid, groups;
    } source = {16, 0, 0, message->group};
    if (capacity >= payload + AETHER_POSIX_MESSAGE_SOURCE_MAX)
        memcpy((uint8_t *)window + capacity - AETHER_POSIX_MESSAGE_SOURCE_MAX,
               &source, sizeof(source));
    control->flags = 0;
    if (!peek) {
        socket->head = message->next;
        if (socket->head == NULL) {
            socket->tail = NULL;
            socket->ready &= ~AETHER_NET_READABLE;
            posix_poll_publish(&socket->poll, socket->ready);
        }
        socket->queued -= message->length;
        ufree(message);
    }
    return AETHER_OK;
}
int posix_inet_message(struct posix_process *process,
                       struct aether_posix_control *control,
                       aether_handle_t memory,
                       const struct aether_completion *completion,
                       uint32_t page, bool send) {
    uint64_t descriptor = control->arguments[0];
    if (descriptor >= AETHER_POSIX_FD_LIMIT)
        return AETHER_BAD_HANDLE;
    struct posix_description *description =
        process->descriptors[descriptor].description;
    if (description == NULL || description->socket == NULL ||
        description->socket->inet == NULL)
        return AETHER_BAD_HANDLE;
    uint64_t payload = control->arguments[1], ancillary = control->arguments[2],
             descriptors = control->arguments[3];
    uint64_t address_length = send ? control->arguments[4] : 0;
    uint64_t flags = control->arguments[send ? 5 : 4];
    size_t address_at = (size_t)payload;
    if (payload > AETHER_POSIX_TRANSFER_MAX ||
        descriptors > AETHER_POSIX_MESSAGE_FD_MAX ||
        ancillary > AETHER_POSIX_MESSAGE_CONTROL_MAX ||
        address_length > AETHER_POSIX_MESSAGE_ADDRESS_MAX ||
        (send && (ancillary != 0 || descriptors != 0)) ||
        (flags & ~(uint64_t)(AETHER_POSIX_MESSAGE_NONBLOCK |
                             (send ? 0U
                                   : AETHER_POSIX_MESSAGE_PEEK |
                                         AETHER_POSIX_MESSAGE_ERRQUEUE |
                                         AETHER_POSIX_MESSAGE_CLOEXEC |
                                         AETHER_POSIX_MESSAGE_CREDENTIALS))) !=
            0 ||
        completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 ||
        completion->length > AETHER_POSIX_TRANSFER_MAX ||
        completion->length < payload ||
        (send && address_length != 0 &&
         completion->length < address_at + address_length) ||
        (!send && completion->length <
                      payload + descriptors * sizeof(int32_t) + ancillary))
        return AETHER_INVALID;
    struct aether_net_control net = {
        .operation = send ? AETHER_NET_SEND : AETHER_NET_RECEIVE,
        .length = (uint32_t)payload,
        .flags =
            ((flags & AETHER_POSIX_MESSAGE_PEEK) != 0 ? AETHER_NET_PEEK : 0) |
            ((flags & AETHER_POSIX_MESSAGE_ERRQUEUE) != 0 ? AETHER_NET_ERRQUEUE
                                                          : 0)};
    size_t size =
        ((size_t)completion->length + page - 1U) & ~((size_t)page - 1U);
    uintptr_t window = 0;
    /* The netserver maps the transferred buffer itself. */
    bool local_window =
        address_length != 0 || description->socket->inet->route ||
        (!send && (description->socket->type == POSIX_SOCKET_DGRAM ||
                   description->socket->domain == 17));
    if (local_window) {
        uint32_t protection =
            send ? AETHER_PROT_READ : AETHER_PROT_READ | AETHER_PROT_WRITE;
        int64_t mapped = aether_map_any(0, memory, 0, size, protection);
        if (mapped < 0)
            return (int)mapped;
        window = (uintptr_t)mapped;
    }
    int result = AETHER_OK;
    if (!description->socket->inet->route && address_length != 0)
        result = decode(description->socket, (uint8_t *)window + address_at,
                        (size_t)address_length, &net.address);
    if (result == AETHER_OK) {
        ulock_lock(&lock);
        if (description->socket->inet->route) {
            if (send && description->socket->protocol == 0 &&
                !posix_capable(process, AETHER_POSIX_CAP_NET_ADMIN)) {
                for (size_t offset = 0; offset + 16U <= payload;) {
                    uint32_t length;
                    uint16_t type;
                    memcpy(&length, (const uint8_t *)window + offset, 4);
                    memcpy(&type, (const uint8_t *)window + offset + 4, 2);
                    if (length < 16 || length > payload - offset)
                        break;
                    if (type == 16 || type == 17 || type == 19 || type == 20 ||
                        type == 21 || type == 24 || type == 25 || type == 32 ||
                        type == 33) {
                        result = AETHER_POSIX_PERMISSION;
                        break;
                    }
                    offset += (length + 3U) & ~(size_t)3U;
                }
            }
            if (send && result == AETHER_OK)
                result =
                    netlink_port(description->socket->inet, 0, process->pid);
            if (result == AETHER_OK)
                result = route_message(
                    description->socket->inet, control, window,
                    (size_t)completion->length, (size_t)payload,
                    (size_t)address_length, send,
                    (flags & AETHER_POSIX_MESSAGE_PEEK) != 0,
                    posix_capable(process, AETHER_POSIX_CAP_NET_ADMIN));
            if (result == AETHER_OK && !send &&
                (flags & AETHER_POSIX_MESSAGE_CREDENTIALS) != 0 &&
                (description->socket->options & POSIX_SOCKET_PASSCRED) != 0) {
                const size_t meaningful = sizeof(struct route_credentials);
                const size_t aligned = route_control_align(meaningful);
                if (ancillary >= aligned) {
                    struct route_credentials credentials = {
                        .length = meaningful,
                        .level = 1, /* SOL_SOCKET */
                        .type = 2,  /* SCM_CREDENTIALS */
                        .pid = 0,   /* the netlink kernel port */
                        .uid = 0,
                        .gid = 0};
                    uint8_t *control_bytes =
                        (uint8_t *)window + (size_t)payload +
                        (size_t)descriptors * sizeof(int32_t);
                    memcpy(control_bytes, &credentials, meaningful);
                    memset(control_bytes + meaningful, 0, aligned - meaningful);
                    control->arguments[1] = aligned;
                } else {
                    control->arguments[3] |= AETHER_POSIX_MESSAGE_TRUNCATED;
                }
            }
        } else if (!send && (flags & AETHER_POSIX_MESSAGE_NONBLOCK) != 0 &&
                   (flags & (AETHER_POSIX_MESSAGE_PEEK |
                             AETHER_POSIX_MESSAGE_ERRQUEUE)) == 0 &&
                   description->socket->type == POSIX_SOCKET_STREAM &&
                   description->socket->inet->connection == 1 &&
                   description->socket->inet->error == 0 &&
                   (description->socket->inet->ready &
                    (AETHER_NET_READABLE | AETHER_NET_ERROR |
                     AETHER_NET_HANGUP)) == 0)
            /* A connected stream the service last called unreadable has
             * nothing to give a read that will not wait: bytes that have
             * arrived since are on their way here as an event, and that event
             * is what wakes a poll for them, just as it would after the
             * service had said so itself. */
            result = AETHER_BUSY;
        else
            result = request(description->socket->inet, &net, memory,
                             (size_t)completion->length,
                             AETHER_RIGHT_READ | AETHER_RIGHT_MAP |
                                 AETHER_RIGHT_TRANSFER |
                                 (send ? 0U : AETHER_RIGHT_WRITE));
        ulock_unlock(&lock);
    }
    if (result == AETHER_OK && !description->socket->inet->route) {
        struct aether_net_error error_info = {0};
        if (!send && (net.flags & AETHER_NET_ERROR_INFO) != 0)
            memcpy(&error_info, (uint8_t *)window + payload,
                   sizeof(error_info));
        memset(control->arguments, 0, sizeof(control->arguments));
        control->arguments[0] = net.length;
        control->flags = 0;
        if (!send && net.address.family != 0) {
            if (completion->length >= payload + descriptors * sizeof(int32_t) +
                                          ancillary +
                                          AETHER_POSIX_MESSAGE_SOURCE_MAX) {
                size_t length = encode(&net.address,
                                       (uint8_t *)window + completion->length -
                                           AETHER_POSIX_MESSAGE_SOURCE_MAX);
                control->arguments[3] = AETHER_POSIX_MESSAGE_ADDRESS;
                control->arguments[5] = length;
            }
            if ((net.flags & AETHER_NET_TRUNCATED) != 0)
                control->arguments[3] |= AETHER_POSIX_MESSAGE_PAYLOAD_TRUNCATED;
            control->arguments[0] = net.value;
        }
        if (!send && description->socket->domain != 17 &&
            description->socket->type == POSIX_SOCKET_DGRAM) {
            uint8_t *out =
                (uint8_t *)window + payload + descriptors * sizeof(int32_t);
            size_t used = 0;
            struct posix_inet_socket *inet = description->socket->inet;
            bool complete = true;
            if ((flags & AETHER_POSIX_MESSAGE_ERRQUEUE) != 0) {
                uint8_t extended[44] = {0};
                struct {
                    uint32_t error;
                    uint8_t origin, type, code, padding;
                    uint32_t info, data;
                } details = {error_info.error,
                             error_info.origin,
                             error_info.type,
                             error_info.code,
                             0,
                             error_info.info,
                             0};
                memcpy(extended, &details, sizeof(details));
                struct aether_net_address offender = {
                    .family = error_info.family, .scope = error_info.scope};
                memcpy(offender.bytes, error_info.offender, 16);
                size_t length = encode(&offender, extended + sizeof(details));
                complete =
                    (net.flags & AETHER_NET_ERROR_INFO) != 0 &&
                    append_control(out, (size_t)ancillary, &used,
                                   description->socket->domain == 2 ? 0 : 41,
                                   description->socket->domain == 2 ? 11 : 25,
                                   extended, sizeof(details) + length);
            } else {
                if (inet->receive_hop_limit) {
                    int32_t hop_limit =
                        (int32_t)(net.flags >> AETHER_NET_HOPLIMIT_SHIFT);
                    complete = append_control(
                        out, (size_t)ancillary, &used,
                        description->socket->domain == 2 ? 0 : 41,
                        description->socket->domain == 2 ? 2 : 52, &hop_limit,
                        sizeof(hop_limit));
                }
                if (inet->timestamp != 0) {
                    struct {
                        int64_t seconds, fraction;
                    } time = {(int64_t)(net.reserved / UINT64_C(1000000000)),
                              (int64_t)(net.reserved % UINT64_C(1000000000))};
                    if (inet->timestamp == 29)
                        time.fraction /= 1000;
                    complete = append_control(out, (size_t)ancillary, &used, 1,
                                              (int32_t)inet->timestamp, &time,
                                              sizeof(time)) &&
                               complete;
                }
            }
            control->arguments[1] = used;
            if (!complete)
                control->arguments[3] |= AETHER_POSIX_MESSAGE_TRUNCATED;
        }
    }
    if (result == AETHER_OK && !send && description->socket->domain == 17 &&
        description->socket->inet->packet_auxiliary && ancillary != 0) {
        struct {
            size_t length;
            int32_t level, type;
            uint32_t status, length_on_wire, captured;
            uint16_t mac_offset, network_offset, vlan_tci, vlan_tpid;
        } auxiliary = {.length = 36,
                       .level = 263,
                       .type = 8,
                       .status = 1,
                       .length_on_wire = net.value,
                       .captured = net.length,
                       .network_offset =
                           description->socket->type == POSIX_SOCKET_RAW ? 14U
                                                                         : 0U};
        size_t aligned = route_control_align(36);
        if (ancillary >= aligned) {
            memcpy((uint8_t *)window + payload, &auxiliary, aligned);
            control->arguments[1] = aligned;
        } else
            control->arguments[3] |= AETHER_POSIX_MESSAGE_TRUNCATED;
    }
    if (window != 0)
        (void)aether_unmap(0, window, size);
    if (result == AETHER_BUSY && (flags & AETHER_POSIX_MESSAGE_NONBLOCK) == 0 &&
        (description->status & AETHER_POSIX_NONBLOCK) == 0) {
        if (send)
            process->request->room_waiting = true;
        else
            process->request->message_waiting = true;
        process->request->message_completion = *completion;
        return AETHER_OK;
    }
    return result;
}
static int linux_error(int error) {
    switch (error) {
    case AETHER_OK:
        return 0;
    case AETHER_POSIX_CONNECTION_REFUSED:
        return 111;
    case AETHER_POSIX_CONNECTION_RESET:
        return 104;
    case AETHER_POSIX_NETWORK_UNREACHABLE:
        return 101;
    case AETHER_POSIX_MESSAGE_SIZE:
        return 90;
    case AETHER_TIMED_OUT:
        return 110;
    case AETHER_POSIX_NOT_CONNECTED:
        return 107;
    case AETHER_POSIX_IN_PROGRESS:
        return 115;
    default:
        return 5;
    }
}
static int tcp_keepalive_option(struct posix_socket *socket, uint32_t option,
                                int32_t *value, bool set) {
    if (socket->type != POSIX_SOCKET_STREAM)
        return AETHER_POSIX_NO_OPTION;
    struct aether_net_control control = {
        .operation = set ? AETHER_NET_OPTION : AETHER_NET_GET_OPTION,
        .value = AETHER_NET_TCP_KEEPIDLE + (option - 4),
        .flags = set ? (uint32_t)*value : 0};
    ulock_lock(&lock);
    int result = request(socket->inet, &control, 0, 0, 0);
    ulock_unlock(&lock);
    if (result == AETHER_OK && !set)
        *value = (int32_t)control.flags;
    return result;
}

int posix_inet_setsockopt(struct posix_socket *socket, uint32_t level,
                          uint32_t option, const void *value, size_t length) {
    if (socket->inet->route) {
        /* Route and generic-netlink sockets use a fixed shared-memory transfer
         * ring. */
        if (length != sizeof(int32_t))
            return AETHER_INVALID;
        int32_t number;
        memcpy(&number, value, sizeof(number));
        if (level == 1 && option == 16) {
            if (number != 0)
                socket->options |= POSIX_SOCKET_PASSCRED;
            else
                socket->options &= ~POSIX_SOCKET_PASSCRED;
            return AETHER_OK;
        }
        if (level == 270 && (option == 1 || option == 2)) {
            if (number < 1 || number > 32)
                return AETHER_INVALID;
            ulock_lock(&lock);
            if (option == 1)
                socket->inet->groups |= 1U << ((uint32_t)number - 1U);
            else
                socket->inet->groups &= ~(1U << ((uint32_t)number - 1U));
            ulock_unlock(&lock);
            return AETHER_OK;
        }
        if (level == 1 && (option == 7 || option == 8 || option == 16 ||
                           option == 32 || option == 33))
            return AETHER_OK;
        if (level == 270 && option >= 1 && option <= 12)
            return AETHER_OK;
        return AETHER_NOT_SUPPORTED;
    }
    if (level == 1 && option == 26) {
        if (length == 0 || length > AETHER_POSIX_OPTION_MAX)
            return AETHER_INVALID;
        size_t size = (length + page_size - 1U) & ~((size_t)page_size - 1U);
        int64_t memory =
            aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0)
            return (int)memory;
        int64_t window = aether_map_any(0, (aether_handle_t)memory, 0, size,
                                        AETHER_PROT_READ | AETHER_PROT_WRITE);
        int result = (int)window;
        if (window >= 0) {
            memcpy((void *)(uintptr_t)window, value, length);
            struct aether_net_control control = {.operation = AETHER_NET_OPTION,
                                                 .value = 26};
            ulock_lock(&lock);
            result = request(
                socket->inet, &control, (aether_handle_t)memory, length,
                AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP);
            ulock_unlock(&lock);
            (void)aether_unmap(0, (uintptr_t)window, size);
        }
        (void)aether_destroy_handle((aether_handle_t)memory);
        return result;
    }
    if (length == 1 && level == 0 && option == 33) {
        int32_t ttl = *(const uint8_t *)value;
        return posix_inet_setsockopt(socket, level, option, &ttl, sizeof(ttl));
    }
    if (length != sizeof(int32_t))
        return AETHER_INVALID;
    int32_t number;
    memcpy(&number, value, sizeof(number));
    if (level == 6 && option >= 4 && option <= 6)
        return tcp_keepalive_option(socket, option, &number, true);
    /* AF_INET6 sockets own IPv6 PCBs, so this is their existing behavior. */
    if (level == 41 && option == 26) {
        if (socket->domain != 10)
            return AETHER_POSIX_NO_OPTION;
        if (number != 0 && number != 1)
            return AETHER_INVALID;
        if (number == 1)
            return AETHER_OK;
        return AETHER_POSIX_NOT_SUPPORTED;
    }
    if (((level == 1 && (option == 29 || option == 35)) ||
         (level == 0 && (option == 11 || option == 12)) ||
         (level == 41 && (option == 25 || option == 51))) &&
        socket->type != POSIX_SOCKET_DGRAM)
        return AETHER_NOT_SUPPORTED;
    if ((level == 0 && option == 12) || (level == 41 && option == 51)) {
        if ((level == 0 && socket->domain != 2) ||
            (level == 41 && socket->domain != 10))
            return AETHER_NOT_SUPPORTED;
        socket->inet->receive_hop_limit = number != 0;
        return AETHER_OK;
    }
    if ((socket->domain == 17 && level == 263 && option == 8) ||
        (level == 1 &&
         (option == 6 || option == 62 || option == 29 || option == 35)) ||
        (level == 0 &&
         (option == 1 || option == 2 || option == 11 || option == 33)) ||
        (level == 41 &&
         (option == 16 || option == 18 || option == 25 || option == 67))) {
        struct aether_net_control control = {
            .operation = AETHER_NET_OPTION,
            .value = level == 1   ? option
                     : level == 0 ? 0x20000U | option
                                  : (level << 16) | option,
            .flags = (uint32_t)number};
        ulock_lock(&lock);
        int result = request(socket->inet, &control, 0, 0, 0);
        if (result == AETHER_OK && socket->domain == 17 && level == 263 &&
            option == 8)
            socket->inet->packet_auxiliary = number != 0;
        if (result == AETHER_OK && level == 1 && (option == 29 || option == 35))
            socket->inet->timestamp = number != 0 ? option : 0;
        if (result == AETHER_OK &&
            ((level == 0 && option == 11) || (level == 41 && option == 25)))
            socket->inet->receive_errors = number != 0;
        ulock_unlock(&lock);
        return result;
    }
    uint32_t flag;
    if (level == 1 && option == 2)
        flag = POSIX_SOCKET_REUSEADDR;
    else if (level == 1 && option == 9)
        flag = POSIX_SOCKET_KEEPALIVE;
    else if (level == 6 && option == 1)
        flag = 0;
    else
        return AETHER_POSIX_NO_OPTION;
    struct aether_net_control control = {.operation = AETHER_NET_OPTION,
                                         .value = flag != 0 ? option : 0x10001U,
                                         .flags = number != 0};
    ulock_lock(&lock);
    int result = request(socket->inet, &control, 0, 0, 0);
    if (result == AETHER_OK) {
        if (flag != 0) {
            if (number != 0)
                socket->options |= flag;
            else
                socket->options &= ~flag;
        } else
            socket->inet->nodelay = number != 0;
    }
    ulock_unlock(&lock);
    return result;
}
static int tcp_socket_info(struct posix_inet_socket *socket, void *value,
                           size_t capacity, size_t *length, bool mss_only) {
    int64_t memory =
        aether_memory_create(page_size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int64_t window = aether_map_any(0, (aether_handle_t)memory, 0, page_size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    int result = (int)window;
    if (window >= 0) {
        struct aether_net_control control = {.operation = AETHER_NET_TCP_INFO};
        ulock_lock(&lock);
        result =
            request(socket, &control, (aether_handle_t)memory,
                    sizeof(struct aether_net_tcp_info),
                    AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP);
        ulock_unlock(&lock);
        if (result == AETHER_OK) {
            const struct aether_net_tcp_info *info = (void *)(uintptr_t)window;
            if (mss_only) {
                *length =
                    capacity < sizeof(info->mss) ? capacity : sizeof(info->mss);
                memcpy(value, &info->mss, *length);
            } else {
                /* Linux TCP_INFO prefix; cumulative counters are unavailable.
                 */
                struct {
                    uint8_t state, ca_state, retransmits, probes, backoff;
                    uint8_t options, window_scale, flags;
                    uint32_t rto, ato, snd_mss, rcv_mss;
                    uint32_t unacked, sacked, lost, retrans, fackets;
                    uint32_t last_data_sent, last_ack_sent, last_data_recv,
                        last_ack_recv;
                    uint32_t pmtu, rcv_ssthresh, rtt, rttvar, snd_ssthresh,
                        snd_cwnd;
                    uint32_t advmss, reordering, rcv_rtt, rcv_space;
                } out = {0};
                static const uint8_t states[] = {7, 10, 2, 3,  1, 4,
                                                 5, 8,  9, 11, 6};
                out.state =
                    info->state < sizeof(states) ? states[info->state] : 7;
                out.retransmits = (uint8_t)info->retransmits;
                out.options = (uint8_t)info->options;
                out.window_scale = (uint8_t)info->window_scale;
                out.rto = info->rto_us;
                out.snd_mss = out.rcv_mss = out.advmss = info->mss;
                out.unacked = info->unacked;
                out.rtt = info->rtt_us;
                out.rttvar = info->rttvar_us;
                out.rcv_space = info->receive_window;
                if (info->mss != 0) {
                    out.snd_cwnd = info->congestion_window / info->mss;
                    out.snd_ssthresh = info->slow_start_threshold / info->mss;
                }
                *length = capacity < sizeof(out) ? capacity : sizeof(out);
                memcpy(value, &out, *length);
            }
        }
        (void)aether_unmap(0, (uintptr_t)window, page_size);
    }
    (void)aether_destroy_handle((aether_handle_t)memory);
    return result;
}

int posix_inet_getsockopt(struct posix_socket *socket, uint32_t level,
                          uint32_t option, void *value, size_t capacity,
                          size_t *length) {
    if (level == 6 && (option == 2 || option == 11))
        return tcp_socket_info(socket->inet, value, capacity, length,
                               option == 2);
    if (capacity < sizeof(int32_t))
        return AETHER_INVALID;
    int32_t number;
    if (level == 6 && option >= 4 && option <= 6) {
        int result = tcp_keepalive_option(socket, option, &number, false);
        if (result == AETHER_OK) {
            memcpy(value, &number, sizeof(number));
            *length = sizeof(number);
        }
        return result;
    }
    ulock_lock(&lock);
    if (level == 41 && option == 26) {
        if (socket->domain != 10) {
            ulock_unlock(&lock);
            return AETHER_POSIX_NO_OPTION;
        }
        number = 1;
    } else if ((level == 0 && option == 12) || (level == 41 && option == 51))
        number = socket->inet->receive_hop_limit;
    else if ((level == 0 && option == 11) || (level == 41 && option == 25))
        number = socket->inet->receive_errors;
    else if (socket->inet->route && level == 270 && option >= 1 && option <= 12)
        number = 0;
    else if (level == 6 && option == 1)
        number = (int32_t)socket->inet->nodelay;
    else if (level != 1) {
        ulock_unlock(&lock);
        return AETHER_POSIX_NO_OPTION;
    } else
        switch (option) {
        case 2:
            number = (socket->options & POSIX_SOCKET_REUSEADDR) != 0;
            break;
        case 9:
            number = (socket->options & POSIX_SOCKET_KEEPALIVE) != 0;
            break;
        case 3:
            number = (int32_t)socket->type;
            break;
        case 4: {
            if (socket->inet->route) {
                number = 0;
                break;
            }
            struct aether_net_control control = {.operation = AETHER_NET_STATUS,
                                                 .flags = 1};
            int result = request(socket->inet, &control, 0, 0, 0);
            if (socket->inet->error == 0)
                socket->inet->error = result;
            number = linux_error(socket->inet->error);
            socket->inet->error = 0;
            break;
        }
        case 7:
        case 8:
            number = 256 * 1024;
            break;
        case 16:
            number = (socket->options & POSIX_SOCKET_PASSCRED) != 0;
            break;
        case 29:
        case 35:
            number = socket->inet->timestamp == option;
            break;
        case 30:
            number = socket->inet->listening;
            break;
        case 38:
            number = (int32_t)socket->protocol;
            break;
        case 39:
            number = (int32_t)socket->domain;
            break;
        default:
            ulock_unlock(&lock);
            return AETHER_POSIX_NO_OPTION;
        }
    ulock_unlock(&lock);
    memcpy(value, &number, sizeof(number));
    *length = sizeof(number);
    return AETHER_OK;
}
