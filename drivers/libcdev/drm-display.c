#include "drm-display.h"
#include <aether/device.h>
#include <aether/format.h>

#include <aether/ambus.h>
#include <aether/display.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/drm.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <stdatomic.h>

/* Native clients use this endpoint for staged presentation, identification
 * and dma-buf leases. Driver-specific DRM ioctls remain on cdev. */

#define DISPLAY_QUEUE 16U
#define CONNECTION_QUEUE 8U
#define REGISTER_NS UINT64_C(5000000000)

struct connection {
    aether_handle_t queue, session, reply;
    const struct aether_queue_header *mapping;
    /* The dma-buf leases the client took through this connection. */
    uint32_t *leases;
    size_t lease_count;
    uint32_t role;
    bool drawing;
};

static struct {
    aether_handle_t queue, channel;
    const struct aether_queue_header *mapping;
    struct connection *connections;
    size_t count;
    const struct drm_display_ops *ops;
    aether_handle_t memory;
    size_t identity_size;
    atomic_bool ready;
} display;

static void connection_drop(size_t index) {
    struct connection *connection = &display.connections[index];
    if (connection->drawing)
        display.ops->framebuffer(connection->session, connection->role,
                                 AETHER_DISPLAY_CLOSE, NULL, NULL, NULL);
    if (connection->mapping != NULL)
        (void)aether_unmap(0, (uintptr_t)connection->mapping,
                           connection->mapping->mapping_size);
    aether_handle_t handles[] = {connection->session, connection->reply,
                                 connection->queue};
    for (size_t at = 0; at < sizeof(handles) / sizeof(*handles); ++at)
        if (handles[at] != 0)
            (void)aether_destroy_handle(handles[at]);
    /* The client drops its leases by closing the connection. */
    for (size_t at = 0; at < connection->lease_count; ++at)
        display.ops->release(connection->leases[at]);
    ufree(connection->leases);
    display.connections[index] = display.connections[--display.count];
}

static int send_control(aether_handle_t channel, uint32_t operation,
                        int32_t status, uint64_t cookie, aether_handle_t memory,
                        uint64_t length, const uint64_t *arguments) {
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation = operation,
                                             .status = status};
    if (arguments)
        memcpy(control.arguments, arguments, sizeof(control.arguments));
    struct aether_message message = {.cookie = cookie,
                                     .control_length = sizeof(control)};
    if (memory != 0) {
        message.memory = memory;
        message.length = length;
        message.rights =
            AETHER_RIGHT_READ | AETHER_RIGHT_MAP | AETHER_RIGHT_INSPECT;
        if (operation == AETHER_DISPLAY_CREATE)
            message.rights |= AETHER_RIGHT_WRITE;
    }
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(channel, &message);
}

static void connect(const struct aether_completion *completion,
                    aether_handle_t reply, uint32_t role) {
    struct connection connection = {.reply = reply, .role = role};
    int64_t handle = aether_queue_create(CONNECTION_QUEUE);
    int result = (int)handle;
    if (handle >= 0) {
        connection.queue = (aether_handle_t)handle;
        handle = aether_queue_map(connection.queue, 0, 0);
        result = (int)handle;
    }
    if (handle >= 0) {
        connection.mapping =
            (const struct aether_queue_header *)(uintptr_t)handle;
        handle = aether_channel_create(connection.queue);
        result = (int)handle;
    }
    struct connection *grown = NULL;
    if (handle >= 0) {
        connection.session = (aether_handle_t)handle;
        grown =
            urealloc(display.connections, (display.count + 1) * sizeof(*grown));
        result = grown != NULL ? AETHER_OK : AETHER_NO_MEMORY;
    }
    if (result == AETHER_OK) {
        display.connections = grown;
        display.connections[display.count++] = connection;
        struct aether_display_control control = {
            .version = AETHER_DISPLAY_VERSION,
            .operation = AETHER_DISPLAY_CONNECT};
        struct aether_message message = {.capability = connection.session,
                                         .rights = AETHER_RIGHT_WRITE,
                                         .cookie = completion->cookie,
                                         .control_length = sizeof(control)};
        memcpy(message.control, &control, sizeof(control));
        if (aether_channel_send(reply, &message) != AETHER_OK)
            connection_drop(display.count - 1U);
        return;
    }
    (void)send_control(reply, AETHER_DISPLAY_CONNECT, result,
                       completion->cookie, 0, 0, 0);
    if (connection.mapping != NULL)
        (void)aether_unmap(0, (uintptr_t)connection.mapping,
                           connection.mapping->mapping_size);
    if (connection.session != 0)
        (void)aether_destroy_handle(connection.session);
    if (connection.queue != 0)
        (void)aether_destroy_handle(connection.queue);
    (void)aether_destroy_handle(reply);
}

/* The client leases the dma-bufs it creates, so the buffer outlives its
 * handles. */
static int hold(struct connection *connection, aether_handle_t memory,
                uint32_t *id) {
    if (!display.ops->hold || !display.ops->release)
        return AETHER_NOT_SUPPORTED;
    if (memory == 0)
        return AETHER_INVALID;
    uint32_t *grown = urealloc(connection->leases,
                               (connection->lease_count + 1U) * sizeof(*grown));
    if (grown == NULL)
        return AETHER_NO_MEMORY;
    connection->leases = grown;
    *id = display.ops->hold(memory);
    if (*id == 0)
        return AETHER_NOT_FOUND;
    connection->leases[connection->lease_count++] = *id;
    return AETHER_OK;
}

static int let_go(struct connection *connection, uint32_t id) {
    for (size_t at = 0; at < connection->lease_count; ++at) {
        if (connection->leases[at] != id)
            continue;
        connection->leases[at] = connection->leases[--connection->lease_count];
        display.ops->release(id);
        return AETHER_OK;
    }
    return AETHER_NOT_FOUND;
}

static void serve(size_t index) {
    struct connection *connection = &display.connections[index];
    for (;;) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        if (aether_queue_receive(connection->queue, connection->mapping,
                                 &completion, &capability) != AETHER_OK)
            return;
        struct aether_display_control control;
        int decoded = aether_display_decode(&completion, &control);
        if (decoded == AETHER_OK) {
            uint64_t out[AETHER_DISPLAY_SLOTS] = {0}, length = 0;
            aether_handle_t memory = 0;
            int result = AETHER_NOT_SUPPORTED;
            if (control.operation == AETHER_DISPLAY_IDENTITY) {
                /* The number is reserved before the DRM endpoint can be
                 * registered. Publish its identity only once both can serve. */
                result = AETHER_BUSY;
                if (atomic_load_explicit(&display.ready,
                                         memory_order_acquire)) {
                    memory = display.memory;
                    length = out[0] = display.identity_size;
                    result = AETHER_OK;
                }
            } else if (control.operation == AETHER_DISPLAY_HOLD &&
                       !connection->drawing) {
                uint32_t id = 0;
                result = hold(connection, capability, &id);
                out[0] = id;
            } else if (control.operation == AETHER_DISPLAY_DESTROY &&
                       !connection->drawing) {
                result = let_go(connection, (uint32_t)control.arguments[0]);
            } else if ((connection->role == AETHER_DISPLAY_CONSOLE ||
                        connection->role == AETHER_DISPLAY_MASTER) &&
                       !connection->lease_count && display.ops->framebuffer) {
                result = display.ops->framebuffer(
                    connection->session, connection->role, control.operation,
                    control.arguments, out, &memory);
                if (result == AETHER_OK &&
                    control.operation == AETHER_DISPLAY_CREATE) {
                    connection->drawing = true;
                    length = out[2];
                }
            }
            (void)send_control(connection->reply, control.operation, result,
                               completion.cookie, memory, length, out);
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
    }
}

static void display_main(void *unused) {
    (void)unused;
    struct aether_queue_wait *waits = NULL;
    size_t capacity = 0;
    for (;;) {
        for (;;) {
            struct aether_completion completion;
            aether_handle_t capability = 0;
            if (aether_queue_receive(display.queue, display.mapping,
                                     &completion, &capability) != AETHER_OK)
                break;
            struct aether_display_control control;
            if (capability != 0 &&
                completion.flags == AETHER_COMPLETION_CHANNEL &&
                aether_display_decode(&completion, &control) == AETHER_OK &&
                control.operation == AETHER_DISPLAY_CONNECT)
                connect(&completion, capability, control.flags);
            else if (capability != 0)
                (void)aether_destroy_handle(capability);
        }
        for (size_t index = 0; index < display.count;) {
            if (aether_channel_status(display.connections[index].reply) !=
                AETHER_OK) {
                connection_drop(index);
                continue;
            }
            serve(index);
            ++index;
        }
        if (capacity < display.count + 1U) {
            struct aether_queue_wait *grown =
                urealloc(waits, (display.count + 1U) * sizeof(*waits));
            if (grown != NULL) {
                waits = grown;
                capacity = display.count + 1U;
            }
        }
        size_t count = 0;
        if (capacity != 0) {
            waits[count++] = (struct aether_queue_wait){
                display.queue, aether_queue_sequence(display.mapping)};
            for (size_t index = 0; index < display.count && count < capacity;
                 ++index)
                waits[count++] = (struct aether_queue_wait){
                    display.connections[index].queue,
                    aether_queue_sequence(display.connections[index].mapping)};
        }
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        (void)aether_wait_queues(waits, count,
                                 (uint64_t)now + UINT64_C(1000000000));
    }
}

static int identity_memory(const struct aether_display_identity *identity) {
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
        sizeof(kernel))
        return AETHER_FAULT;
    display.identity_size = kernel.page_size;
    int64_t memory = aether_memory_create(display.identity_size,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    display.memory = (aether_handle_t)memory;
    return aether_memory_write(display.memory, 0, identity, sizeof(*identity));
}

/* Take the first free `display/<n>`; the bus answers on our queue. */
static int register_name(aether_handle_t bus, uint32_t *assigned) {
    for (uint32_t number = 0; number < AETHER_DRM_RENDER_BASE; ++number) {
        char name[AMBUS_NAME_SIZE];
        usnprintf(name, sizeof(name), "display/%u", number);
        int result = ambus_register(bus, display.channel, name, number + 1U);
        if (result != AETHER_OK)
            return result;
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        uint64_t deadline = (uint64_t)now + REGISTER_NS;
        for (;;) {
            struct aether_completion completion;
            aether_handle_t capability = 0;
            result = aether_queue_receive(display.queue, display.mapping,
                                          &completion, &capability);
            if (result == AETHER_BUSY) {
                now = aether_clock(AETHER_CLOCK_MONOTONIC);
                if (now < 0 || (uint64_t)now >= deadline)
                    return AETHER_TIMED_OUT;
                (void)aether_queue_wait(display.queue, display.mapping,
                                        deadline);
                continue;
            }
            if (result != AETHER_OK)
                return result;
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            struct ambus_control control;
            if (ambus_decode(&completion, &control) != AETHER_OK ||
                control.operation != AMBUS_REGISTER ||
                completion.cookie != number + 1U)
                continue;
            if (control.status == AETHER_OK) {
                *assigned = number;
                return AETHER_OK;
            }
            if (control.status != AETHER_EXISTS)
                return control.status;
            break;
        }
    }
    return AETHER_LIMIT;
}

int drm_display_publish(aether_handle_t bus,
                        const struct aether_display_identity *identity,
                        const struct drm_display_ops *ops, uint32_t *number) {
    display.ops = ops;
    int result = identity_memory(identity);
    if (result != AETHER_OK)
        return result;
    int64_t handle = aether_queue_create(DISPLAY_QUEUE);
    if (handle < 0)
        return (int)handle;
    display.queue = (aether_handle_t)handle;
    handle = aether_queue_map(display.queue, 0, 0);
    if (handle < 0)
        return (int)handle;
    display.mapping = (const struct aether_queue_header *)(uintptr_t)handle;
    handle = aether_channel_create(display.queue);
    if (handle < 0)
        return (int)handle;
    display.channel = (aether_handle_t)handle;
    result = register_name(bus, number);
    if (result != AETHER_OK)
        return result;
    return ops->start(display_main, NULL);
}

void drm_display_ready(void) {
    atomic_store_explicit(&display.ready, true, memory_order_release);
}
