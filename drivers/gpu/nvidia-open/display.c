#include "drm.h"
#include "server.h"
#include "thread.h"

#include <aether/ambus.h>
#include <aether/display.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

/* posix finds cards by walking `display/<n>` and asking each who it is; the
 * card itself is served over cdev, so this answers only that question. */

#define DISPLAY_NAMES 10U
#define DISPLAY_QUEUE 16U
#define CONNECTION_QUEUE 8U
#define REGISTER_NS UINT64_C(5000000000)

uint32_t nvidia_display_number = UINT32_MAX;

struct connection {
    aether_handle_t queue, session, reply;
    const struct aether_queue_header *mapping;
    /* The dma-buf leases posix took through this connection. */
    uint32_t *leases;
    size_t lease_count;
};

static struct {
    aether_handle_t queue, channel;
    const struct aether_queue_header *mapping;
    struct connection *connections;
    size_t count;
    struct nvidia_thread thread;
    aether_handle_t memory;
    size_t identity_size;
} display;

static void connection_drop(size_t index) {
    struct connection *connection = &display.connections[index];
    if (connection->mapping != NULL)
        (void)aether_unmap(0, (uintptr_t)connection->mapping,
                           connection->mapping->mapping_size);
    aether_handle_t handles[] = {connection->session, connection->reply,
                                 connection->queue};
    for (size_t at = 0; at < sizeof(handles) / sizeof(*handles); ++at)
        if (handles[at] != 0)
            (void)aether_destroy_handle(handles[at]);
    /* posix lets go of its last lease by closing the connection. */
    for (size_t at = 0; at < connection->lease_count; ++at)
        drm_lease_release(connection->leases[at]);
    ufree(connection->leases);
    display.connections[index] = display.connections[--display.count];
}

static int send_control(aether_handle_t channel, uint32_t operation,
                        int32_t status, uint64_t cookie, aether_handle_t memory,
                        uint64_t length, uint64_t argument) {
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation = operation,
                                             .status = status};
    control.arguments[0] = argument;
    struct aether_message message = {.cookie = cookie,
                                     .control_length = sizeof(control)};
    if (memory != 0) {
        message.memory = memory;
        message.length = length;
        message.rights =
            AETHER_RIGHT_READ | AETHER_RIGHT_MAP | AETHER_RIGHT_INSPECT;
    }
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(channel, &message);
}

static void connect(const struct aether_completion *completion,
                    aether_handle_t reply) {
    struct connection connection = {.reply = reply};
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

/* posix leases every dma-buf it makes, so the buffer outlives its handles. */
static int hold(struct connection *connection, aether_handle_t memory,
                uint32_t *id) {
    struct aether_dma_info info;
    if (memory == 0)
        return AETHER_INVALID;
    int result = aether_dma_info(memory, &info);
    if (result != AETHER_OK)
        return result;
    uint32_t *grown = urealloc(connection->leases,
                               (connection->lease_count + 1U) * sizeof(*grown));
    if (grown == NULL)
        return AETHER_NO_MEMORY;
    connection->leases = grown;
    *id = drm_lease_hold(info.address, info.size);
    if (*id == 0)
        return AETHER_NO_MEMORY;
    connection->leases[connection->lease_count++] = *id;
    return AETHER_OK;
}

static int let_go(struct connection *connection, uint32_t id) {
    for (size_t at = 0; at < connection->lease_count; ++at) {
        if (connection->leases[at] != id)
            continue;
        connection->leases[at] = connection->leases[--connection->lease_count];
        drm_lease_release(id);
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
        if (decoded == AETHER_OK && control.operation == AETHER_DISPLAY_HOLD) {
            uint32_t id = 0;
            int result = hold(connection, capability, &id);
            (void)send_control(connection->reply, AETHER_DISPLAY_HOLD, result,
                               completion.cookie, 0, 0, id);
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        if (decoded != AETHER_OK || control.operation == AETHER_DISPLAY_HOLD)
            continue;
        /* The size is what posix maps, so it is the whole page, as virtio's. */
        if (control.operation == AETHER_DISPLAY_IDENTITY)
            (void)send_control(connection->reply, AETHER_DISPLAY_IDENTITY,
                               AETHER_OK, completion.cookie, display.memory,
                               display.identity_size, display.identity_size);
        else if (control.operation == AETHER_DISPLAY_DESTROY)
            (void)send_control(
                connection->reply, AETHER_DISPLAY_DESTROY,
                let_go(connection, (uint32_t)control.arguments[0]),
                completion.cookie, 0, 0, 0);
        else
            (void)send_control(connection->reply, control.operation,
                               AETHER_NOT_SUPPORTED, completion.cookie, 0, 0,
                               0);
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
                connect(&completion, capability);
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

static int identity_memory(void) {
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
    struct aether_display_identity identity = {0};
    memcpy(identity.name, "nvidia-drm", 10);
    memcpy(identity.date, "20160202", 8);
    memcpy(identity.description, "NVIDIA DRM driver", 17);
    if (nvidia_gpu_count != 0) {
        const nv_state_t *nv = &nvidia_gpus[0]->nv;
        identity.vendor = nv->pci_info.vendor_id;
        identity.device = nv->pci_info.device_id;
        identity.subsystem_vendor = nv->subsystem_vendor;
        identity.subsystem_device = nv->subsystem_id;
        identity.segment = (uint16_t)nv->pci_info.domain;
        identity.bus = nv->pci_info.bus;
        identity.slot = nv->pci_info.slot;
        identity.function = nv->pci_info.function;
        identity.pci = 1;
    }
    return aether_memory_write(display.memory, 0, &identity, sizeof(identity));
}

/* Take the first free `display/<n>`; the bus answers on our queue. */
static int register_name(aether_handle_t bus) {
    for (uint32_t number = 0; number < DISPLAY_NAMES; ++number) {
        char name[] = "display/0";
        name[8] = (char)('0' + number);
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
                nvidia_display_number = number;
                return AETHER_OK;
            }
            if (control.status != AETHER_EXISTS)
                return control.status;
            break;
        }
    }
    return AETHER_LIMIT;
}

int nvidia_display_publish(aether_handle_t bus) {
    int result = identity_memory();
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
    result = register_name(bus);
    if (result != AETHER_OK)
        return result;
    return nvidia_thread_start(&display.thread, display_main, NULL) == NV_OK
               ? AETHER_OK
               : AETHER_NO_MEMORY;
}
