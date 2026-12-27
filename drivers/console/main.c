#include "serial.h"
#include "terminal.h"
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/console.h>
#include <aether/string.h>
#include <aether/syscall.h>

#define CONNECTION_LIMIT 32U
#define POLL_INTERVAL UINT64_C(1000000)
#define RESPONSE_TIMEOUT UINT64_C(1000000000)
#define MANAGEMENT_TAG UINT64_C(1)
/* The largest terminal route the console will take. */
#define ROUTE_LIMIT UINT32_C(0x10000)

struct connection {
    aether_handle_t queue;
    aether_handle_t channel;
    aether_handle_t reply;
    aether_handle_t memory;
    aether_handle_t route_memory;
    uintptr_t mapping;
    uintptr_t data;
    size_t mapped;
    uintptr_t route_address;
    /* How much of its address space the route took, which is the route rounded
     * up to a page -- an unmapping has to name the same length the mapping was
     * made with, and a route is not a whole number of pages. */
    size_t route_length;
    size_t prefix;
    uint32_t access;
    uint32_t process_slot;
    uint64_t sender_program;
    uint64_t sender_thread;
    struct aether_terminal_event access_event;
    bool access_ready;
    uint64_t access_deadline;
    bool management;
    bool pending;
    bool admitted;
    uint64_t admitted_epoch;
    bool responding;
    bool closing;
    uint64_t deadline;
    size_t transferred;
    size_t minimum;
    uint64_t read_timeout;
    uint64_t read_deadline;
    bool canonical;
    struct aether_terminal terminal;
    struct aether_console_control request;
    struct aether_message response;
};

static struct connection connections[CONNECTION_LIMIT];
static struct serial_device serial;
static uintptr_t endpoint_mapping;
static uint32_t page_size;
static uint64_t next_access_token = 1;

static void release_buffer(struct connection *connection) {
    if (connection->mapped != 0)
        (void)aether_unmap(0, connection->data, connection->mapped);
    if (connection->memory != 0)
        (void)aether_destroy_handle(connection->memory);
    connection->memory = 0;
    connection->mapped = 0;
    connection->pending = false;
    connection->admitted = false;
    connection->access_event = (struct aether_terminal_event){0};
    connection->access_ready = false;
    connection->transferred = 0;
}

static void close_connection(struct connection *connection) {
    release_buffer(connection);
    if (connection->route_memory != 0) {
        terminal_unbind((void *)connection->route_address);
        (void)aether_unmap(0, connection->route_address,
                           connection->route_length);
        (void)aether_destroy_handle(connection->route_memory);
        connection->route_memory = 0;
        connection->route_address = 0;
        connection->route_length = 0;
    }
    if (connection->mapping != 0) {
        const struct aether_queue_header *header = (void *)connection->mapping;
        (void)aether_unmap(0, connection->mapping, header->mapping_size);
    }
    if (connection->queue != 0)
        (void)aether_destroy_handle(connection->queue);
    if (connection->channel != 0)
        (void)aether_destroy_handle(connection->channel);
    if (connection->reply != 0)
        (void)aether_destroy_handle(connection->reply);
    *connection = (struct connection){0};
}

static void respond(struct connection *connection, int result, size_t length) {
    struct aether_console_control control = {.version = AETHER_CONSOLE_VERSION,
                                             .operation =
                                                 connection->request.operation,
                                             .status = result,
                                             .length = length};
    memcpy(connection->response.control, &control, sizeof(control));
    connection->response.control_length = sizeof(control);
    connection->responding = true;
    connection->deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + RESPONSE_TIMEOUT;
}

static int create_connection(aether_handle_t reply, uint32_t access,
                             uint64_t cookie, bool management,
                             uint64_t sender_program) {
    uint32_t slot = UINT32_MAX;
    if (!management) {
        struct terminal_peer peer;
        int result = terminal_access_snapshot(sender_program, &slot, &peer);
        if (result != AETHER_OK)
            return result;
        if ((peer.access & access) != access)
            return AETHER_DENIED;
    }
    unsigned int index = 0;
    while (index < CONNECTION_LIMIT && connections[index].reply != 0)
        ++index;
    if (index == CONNECTION_LIMIT)
        return AETHER_LIMIT;
    struct connection *connection = &connections[index];
    *connection =
        (struct connection){.reply = reply,
                            .access = access,
                            .process_slot = slot,
                            .sender_program = sender_program,
                            .management = management,
                            .request = {.operation = AETHER_CONSOLE_CONNECT},
                            .response = {.cookie = cookie}};
    int64_t handle = aether_queue_create(8);
    int result = handle < 0 ? (int)handle : AETHER_OK;

    if (result == AETHER_OK) {
        connection->queue = (uint64_t)handle;
        int64_t address = aether_queue_map(connection->queue, 0, 0);
        result = address < 0 ? (int)address : AETHER_OK;
        if (result == AETHER_OK)
            connection->mapping = (uintptr_t)address;
    }
    if (result == AETHER_OK) {
        handle = aether_channel_create(connection->queue);
        result = handle < 0 ? (int)handle : AETHER_OK;
        if (result == AETHER_OK) {
            connection->channel = (uint64_t)handle;
            connection->response.capability = (uint64_t)handle;
            connection->response.rights = AMBUS_CHANNEL_RIGHTS;
        }
    }
    connection->closing = result != AETHER_OK;
    respond(connection, result, 0);
    return AETHER_OK;
}

static int endpoint_request(aether_handle_t queue, uint32_t *registered) {
    struct aether_completion completion;
    aether_handle_t reply;
    int result = aether_queue_receive(queue, (void *)endpoint_mapping,
                                      &completion, &reply);
    if (result == AETHER_BUSY)
        return AETHER_OK;
    if (result != AETHER_OK)
        return result;
    if (completion.tag > MANAGEMENT_TAG) {
        if (reply != 0)
            (void)aether_destroy_handle(reply);
        return AETHER_OK;
    }
    uint32_t registration = 1U << completion.tag;
    struct ambus_control bus;
    if (ambus_decode(&completion, &bus) == AETHER_OK && reply == 0) {
        if ((*registered & registration) == 0 &&
            bus.operation == AMBUS_REGISTER &&
            completion.cookie == completion.tag + 1) {
            if (bus.status != AETHER_OK)
                return bus.status;
            *registered |= registration;
        }
        return AETHER_OK;
    }
    if (completion.flags != AETHER_COMPLETION_CHANNEL || reply == 0) {
        if (reply != 0)
            (void)aether_destroy_handle(reply);
        return AETHER_OK;
    }
    struct aether_console_control control = {0};
    result = aether_console_decode(&completion, &control);
    if (result == AETHER_OK &&
        (control.operation != AETHER_CONSOLE_CONNECT || control.status != 0 ||
         control.length != 0 || control.flags == 0 ||
         (control.flags & ~(AETHER_CONSOLE_READABLE | AETHER_CONSOLE_WRITABLE |
                            AETHER_CONSOLE_CONTROLLABLE)) != 0))
        result = AETHER_INVALID;
    if (result == AETHER_OK)
        result = completion.sender_thread != 0 && completion.sender_program != 0
                     ? AETHER_OK
                     : AETHER_DENIED;
    if (result == AETHER_OK)
        result =
            (*registered & registration) == 0
                ? AETHER_BUSY
                : create_connection(reply, control.flags, completion.cookie,
                                    completion.tag == MANAGEMENT_TAG,
                                    completion.sender_program);
    if (result != AETHER_OK) {
        control =
            (struct aether_console_control){.version = AETHER_CONSOLE_VERSION,
                                            .operation = AETHER_CONSOLE_CONNECT,
                                            .status = result};
        struct aether_message response = {.cookie = completion.cookie,
                                          .control_length = sizeof(control)};
        memcpy(response.control, &control, sizeof(control));
        (void)aether_channel_send(reply, &response);
        (void)aether_destroy_handle(reply);
    }
    return AETHER_OK;
}

static int bind_terminal(struct connection *connection, aether_handle_t memory,
                         const struct aether_completion *completion) {
    if (!connection->management)
        return AETHER_DENIED;
    if (connection->request.status != 0 || connection->request.flags != 0 ||
        connection->request.length < sizeof(struct aether_terminal_route) ||
        connection->request.length > ROUTE_LIMIT ||
        completion->flags != AETHER_COMPLETION_MEMORY || memory == 0 ||
        completion->offset != 0 ||
        completion->length != connection->request.length)
        return AETHER_INVALID;
    /* The route is mapped whole, rounded up to a page: the console reads rows
     * out of it, and a row past the mapping would be read out of nothing. */
    size_t mapped = (connection->request.length + page_size - 1U) &
                    ~((size_t)page_size - 1U);
    int64_t address = aether_map_any(0, memory, 0, mapped, AETHER_PROT_READ);
    if (address < 0)
        return (int)address;
    int result = terminal_bind((void *)(uintptr_t)address, completion->length,
                               connection->reply);
    if (result == AETHER_OK) {
        connection->route_address = (uintptr_t)address;
        connection->route_memory = memory;
        connection->route_length = mapped;
    } else {
        (void)aether_unmap(0, (uint64_t)address, mapped);
    }
    return result;
}

static void access_response(const struct aether_completion *completion) {
    struct aether_terminal_event event;
    memcpy(&event, completion->control, sizeof(event));
    if (event.version != AETHER_TERMINAL_EVENT_VERSION ||
        event.kind != AETHER_TERMINAL_ACCESS_RESULT || event.reserved[0] != 0 ||
        event.reserved[1] != 0 || event.reserved[2] != 0 || event.token == 0 ||
        (event.status != AETHER_OK && event.status != AETHER_BUSY &&
         event.status != AETHER_DENIED &&
         event.status != AETHER_TERMINAL_JOB_RETRY &&
         event.status != AETHER_TERMINAL_IO_ERROR))
        return;
    for (size_t index = 0; index < CONNECTION_LIMIT; ++index) {
        struct connection *connection = &connections[index];
        const struct aether_terminal_event *requested =
            &connection->access_event;
        if (connection->pending && !connection->access_ready &&
            requested->token == event.token &&
            requested->program == event.program &&
            requested->thread == event.thread &&
            requested->epoch == event.epoch &&
            requested->session == event.session &&
            requested->group == event.group) {
            connection->access_event.status = event.status;
            connection->access_ready = true;
            break;
        }
    }
}

static void receive_request(struct connection *connection) {
    struct aether_completion completion;
    aether_handle_t memory;
    int result = aether_queue_receive(
        connection->queue, (void *)connection->mapping, &completion, &memory);
    if (result == AETHER_BUSY)
        return;
    if (result != AETHER_OK) {
        close_connection(connection);
        return;
    }
    if (completion.sender_thread == 0 ||
        completion.sender_program != connection->sender_program) {
        if (memory != 0)
            (void)aether_destroy_handle(memory);
        return;
    }
    if (connection->route_memory != 0 && memory == 0 && completion.flags == 0 &&
        completion.cookie == 0 && completion.offset == 0 &&
        completion.length == 0 &&
        completion.control_length == sizeof(struct aether_terminal_event)) {
        uint32_t version;
        memcpy(&version, completion.control, sizeof(version));
        if (version == AETHER_TERMINAL_EVENT_VERSION) {
            access_response(&completion);
            return;
        }
    }
    struct aether_console_control decoded = {0};
    result = aether_console_decode(&completion, &decoded);
    if (result == AETHER_OK && decoded.operation == AETHER_CONSOLE_CANCEL &&
        decoded.status == 0 && decoded.flags == 0 && decoded.length == 0 &&
        memory == 0 && completion.flags == 0 && completion.offset == 0 &&
        completion.length == 0) {
        if (connection->pending &&
            connection->response.cookie == completion.cookie) {
            size_t count = connection->transferred;
            release_buffer(connection);
            respond(connection, count != 0 ? AETHER_OK : AETHER_INTERRUPTED,
                    count);
        }
        return;
    }
    if (connection->pending || connection->responding) {
        if (memory != 0)
            (void)aether_destroy_handle(memory);
        close_connection(connection);
        return;
    }
    connection->response.cookie = completion.cookie;
    connection->sender_thread = completion.sender_thread;
    connection->request = decoded;
    if (connection->route_memory != 0 &&
        decoded.operation != AETHER_CONSOLE_CLOSE) {
        if (memory != 0)
            (void)aether_destroy_handle(memory);
        close_connection(connection);
        return;
    }
    if (result == AETHER_OK &&
        decoded.operation == AETHER_CONSOLE_BIND_TERMINAL) {
        result = bind_terminal(connection, memory, &completion);
        if (result != AETHER_OK && memory != 0)
            (void)aether_destroy_handle(memory);
        respond(connection, result, 0);
        return;
    }
    connection->memory = memory;
    const struct aether_console_control *request = &connection->request;
    bool reading = request->operation == AETHER_CONSOLE_READ;
    bool control = request->operation == AETHER_CONSOLE_TERMINAL;
    if (result == AETHER_OK &&
        (request->status != 0 ||
         (request->flags & ~AETHER_CONSOLE_NONBLOCK) != 0))
        result = AETHER_INVALID;
    if (result == AETHER_OK && request->operation == AETHER_CONSOLE_CLOSE) {
        if (memory != 0 || completion.flags != 0 || completion.offset != 0 ||
            completion.length != 0 || request->length != 0 ||
            request->flags != 0)
            result = AETHER_INVALID;
        else
            connection->closing = true;
    } else if (result == AETHER_OK) {
        if (connection->management)
            result = AETHER_DENIED;
        else if (!reading && !control &&
                 request->operation != AETHER_CONSOLE_WRITE)
            result = AETHER_NOT_SUPPORTED;
        else if ((connection->access & (control   ? AETHER_CONSOLE_CONTROLLABLE
                                        : reading ? AETHER_CONSOLE_READABLE
                                                  : AETHER_CONSOLE_WRITABLE)) ==
                 0)
            result = AETHER_DENIED;
        else if (memory == 0 || completion.flags != AETHER_COMPLETION_MEMORY ||
                 completion.length == 0 ||
                 completion.length > AETHER_CONSOLE_MAX_TRANSFER ||
                 completion.length != request->length ||
                 (control &&
                  (completion.length != sizeof(struct aether_terminal) ||
                   request->flags != 0)) ||
                 completion.offset > UINT64_MAX - completion.length)
            result = AETHER_INVALID;
        else {
            size_t prefix = completion.offset & ((size_t)page_size - 1);
            size_t size = (prefix + (size_t)completion.length + page_size - 1) &
                          ~((size_t)page_size - 1);
            int64_t window = aether_map_any(
                0, memory, (size_t)completion.offset - prefix, size,
                AETHER_PROT_READ |
                    (reading || control ? AETHER_PROT_WRITE : 0U));
            result = window < 0 ? (int)window : AETHER_OK;
            if (result == AETHER_OK) {
                connection->data = (uintptr_t)window;
                connection->prefix = prefix;
                connection->mapped = size;
                connection->pending = true;
                if (control)
                    memcpy(&connection->terminal,
                           (void *)(connection->data + prefix),
                           sizeof(connection->terminal));
                if (reading) {
                    connection->canonical = terminal_canonical();
                    connection->minimum = terminal_minimum();
                    if (connection->minimum > completion.length)
                        connection->minimum = (size_t)completion.length;
                    connection->read_timeout = terminal_timeout();
                    connection->read_deadline =
                        connection->minimum == 0 &&
                                connection->read_timeout != 0
                            ? (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                  connection->read_timeout
                            : AETHER_WAIT_FOREVER;
                }
                return;
            }
        }
    }
    release_buffer(connection);
    respond(connection, result, 0);
}

static int authorize_background(struct connection *connection,
                                const struct terminal_peer *peer) {
    bool reading = connection->request.operation == AETHER_CONSOLE_READ;
    bool control = connection->request.operation == AETHER_CONSOLE_TERMINAL;
    bool required =
        reading ||
        (control ? connection->terminal.action != AETHER_TERMINAL_GET &&
                       connection->terminal.action != AETHER_TERMINAL_GET_WINDOW
                 : terminal_tostop());
    bool background = (peer->flags & AETHER_TERMINAL_CONTROLLED) != 0 &&
                      peer->group != peer->foreground;
    if (!background || !required) {
        connection->access_event.token = 0;
        connection->access_ready = false;
        return AETHER_OK;
    }
    if (connection->transferred != 0)
        return AETHER_TERMINAL_JOB_RETRY;
    struct aether_terminal_event *event = &connection->access_event;
    if (event->token != 0 &&
        (event->epoch != peer->epoch || event->session != peer->session ||
         event->group != peer->group)) {
        event->token = 0;
        connection->access_ready = false;
    }
    if (event->token != 0) {
        if (!connection->access_ready)
            return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >=
                           connection->access_deadline
                       ? AETHER_TIMED_OUT
                       : AETHER_BUSY;
        int result = event->status;
        event->token = 0;
        connection->access_ready = false;
        return result;
    }
    if (next_access_token == UINT64_MAX)
        return AETHER_LIMIT;
    *event = (struct aether_terminal_event){
        .version = AETHER_TERMINAL_EVENT_VERSION,
        .kind = reading ? AETHER_TERMINAL_BACKGROUND_READ
                        : AETHER_TERMINAL_BACKGROUND_WRITE,
        .epoch = peer->epoch,
        .session = peer->session,
        .group = peer->group,
        .program = connection->sender_program,
        .thread = connection->sender_thread,
        .token = next_access_token++};
    if (!terminal_access_request(event))
        event->token = 0;
    connection->access_deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + RESPONSE_TIMEOUT;
    return AETHER_BUSY;
}

static void poll_connection(struct connection *connection) {
    if (aether_channel_status(connection->reply) != AETHER_OK) {
        close_connection(connection);
        return;
    }
    if (connection->responding) {
        int result =
            aether_channel_send(connection->reply, &connection->response);
        if (result == AETHER_BUSY &&
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) <
                connection->deadline)
            return;
        if (result != AETHER_OK || connection->closing) {
            close_connection(connection);
            return;
        }
        connection->responding = false;
        connection->response = (struct aether_message){0};
    }
    receive_request(connection);
    if (!connection->pending)
        return;
    struct terminal_peer peer;
    int access = terminal_access_snapshot(connection->sender_program,
                                          &connection->process_slot, &peer);
    if (access == AETHER_BUSY)
        return;
    uint32_t required = connection->request.operation == AETHER_CONSOLE_TERMINAL
                            ? AETHER_TERMINAL_ACCESS_CONTROL
                        : connection->request.operation == AETHER_CONSOLE_READ
                            ? AETHER_TERMINAL_ACCESS_READ
                            : AETHER_TERMINAL_ACCESS_WRITE;
    if (access == AETHER_OK && (peer.access & required) == 0 &&
        (!connection->admitted ||
         connection->request.operation == AETHER_CONSOLE_TERMINAL))
        access = AETHER_DENIED;
    if (access == AETHER_OK && connection->admitted &&
        connection->admitted_epoch != peer.epoch)
        access = AETHER_TERMINAL_IO_ERROR;
    if (access != AETHER_OK) {
        size_t count = connection->transferred;
        release_buffer(connection);
        respond(connection, count != 0 ? AETHER_OK : access, count);
        return;
    }
    connection->admitted = true;
    connection->admitted_epoch = peer.epoch;
    terminal_input_route(&serial, peer.epoch);
    access = authorize_background(connection, &peer);
    if (access == AETHER_BUSY)
        return;
    if (access != AETHER_OK) {
        size_t count = connection->transferred;
        release_buffer(connection);
        respond(connection, count != 0 ? AETHER_OK : access, count);
        return;
    }
    unsigned char *data = (void *)(connection->data + connection->prefix);
    if (connection->request.operation == AETHER_CONSOLE_TERMINAL) {
        int result = terminal_control(&connection->terminal, &serial);
        if (result == AETHER_BUSY)
            return;
        if (result == AETHER_OK)
            memcpy(data, &connection->terminal, sizeof(connection->terminal));
        release_buffer(connection);
        respond(connection, result,
                result == AETHER_OK ? sizeof(connection->terminal) : 0);
        return;
    }
    size_t count = 0;
    size_t limit = connection->request.length;
    bool finished = false;
    if (connection->request.operation == AETHER_CONSOLE_READ) {
        count = terminal_read(data + connection->transferred,
                              limit - connection->transferred, &finished);
        connection->transferred += count;
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (!connection->canonical) {
            if (count != 0 && connection->minimum != 0 &&
                connection->read_timeout != 0)
                connection->read_deadline = now + connection->read_timeout;
            finished = connection->transferred >= connection->minimum;
            if (connection->minimum == 0 && connection->read_timeout != 0)
                finished = connection->transferred != 0;
            if (now >= connection->read_deadline)
                finished = true;
        } else if (count != 0) {
            finished = true;
        }
        count = connection->transferred;
    } else {
        if (limit > 256)
            limit = 256;
        count = terminal_write(data, limit);
        finished = count != 0;
    }
    if (!finished && (connection->request.flags & AETHER_CONSOLE_NONBLOCK) == 0)
        return;
    release_buffer(connection);
    respond(connection, !finished && count == 0 ? AETHER_BUSY : AETHER_OK,
            count);
}

static int publish_endpoint(aether_handle_t bus, aether_handle_t queue,
                            uint64_t tag) {
    int64_t channel = aether_channel_create_tagged(queue, tag);
    if (channel < 0)
        return (int)channel;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + RESPONSE_TIMEOUT;
    int result;
    do {
        result = ambus_register(bus, (uint64_t)channel, "console/0", tag + 1);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    (void)aether_destroy_handle((uint64_t)channel);
    return result;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size != sizeof(*bootstrap) || bootstrap->endpoint == 0 ||
        bootstrap->devices == 0)
        return AETHER_INVALID;
    if (bootstrap->management == 0)
        return AETHER_DENIED;
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
            sizeof(info) ||
        info.page_size == 0 || info.page_size > 65536 ||
        (info.page_size & (info.page_size - 1)) != 0)
        return AETHER_NOT_SUPPORTED;
    page_size = info.page_size;
    terminal_init();
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info device;
        int64_t copied = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                                &device, sizeof(device));
        if (copied == 0)
            return AETHER_NOT_FOUND;
        if (copied != sizeof(device))
            return copied < 0 ? (int)copied : AETHER_INVALID;
        int result =
            serial_open(&serial, bootstrap->devices, &device, page_size);
        if (result == AETHER_NOT_SUPPORTED)
            continue;
        if (result != AETHER_OK)
            return result;
        break;
    }
    int64_t queue = aether_queue_create(16);
    if (queue < 0)
        return (int)queue;
    int64_t endpoint = aether_queue_map((uint64_t)queue, 0, 0);
    if (endpoint < 0)
        return (int)endpoint;
    endpoint_mapping = (uintptr_t)endpoint;
    int result = publish_endpoint(bootstrap->endpoint, (uint64_t)queue, 0);
    if (result == AETHER_OK)
        result = publish_endpoint(bootstrap->management, (uint64_t)queue,
                                  MANAGEMENT_TAG);
    if (result != AETHER_OK)
        return result;
    uint32_t registered = 0;
    unsigned int first = 0;
    for (;;) {
        struct aether_queue_wait waits[CONNECTION_LIMIT + 1] = {0};
        const struct aether_queue_header *header = (void *)endpoint_mapping;
        waits[0] = (struct aether_queue_wait){(uint64_t)queue,
                                              aether_queue_sequence(header)};
        for (unsigned int index = 0; index < CONNECTION_LIMIT; ++index) {
            if (connections[index].mapping != 0) {
                header = (void *)connections[index].mapping;
                waits[index + 1] = (struct aether_queue_wait){
                    connections[index].queue, aether_queue_sequence(header)};
            }
        }
        terminal_poll(&serial);
        result = endpoint_request((uint64_t)queue, &registered);
        if (result != AETHER_OK)
            return result;
        for (unsigned int offset = 0; offset < CONNECTION_LIMIT; ++offset) {
            struct connection *connection =
                &connections[(first + offset) % CONNECTION_LIMIT];
            if (connection->reply != 0)
                poll_connection(connection);
        }
        first = (first + 1) % CONNECTION_LIMIT;
        size_t live = 1;
        for (size_t index = 1; index <= CONNECTION_LIMIT; ++index) {
            if (waits[index].queue != 0 &&
                connections[index - 1].queue == waits[index].queue)
                waits[live++] = waits[index];
        }
        (void)aether_wait_queues(
            waits, live,
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + POLL_INTERVAL);
    }
}
