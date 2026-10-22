#include "device.h"
#include "fs.h"
#include <aether/ambus.h>
#include <aether/block.h>
#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>

#define DEVICE_LIMIT 8U
#define CONNECTION_LIMIT 16U

/* How many queues one wait set can hold: every service, every connection and
 * everything the filesystem layer listens on. */
#define WAIT_LIMIT                                                             \
    (DEVICE_LIMIT + CONNECTION_LIMIT + 8U /* filesystems */                    \
     + 16U /* sessions */)

/* How long the driver may sleep with nothing to do. */
#define POLL_INTERVAL UINT64_C(1000000)

struct block_service {
    struct block_device block;
    aether_handle_t queue;
    aether_handle_t channel;
    uintptr_t mapping;
    bool registered;
};

struct connection {
    struct block_service *service;
    aether_handle_t queue;
    aether_handle_t channel;
    aether_handle_t reply;
    aether_handle_t memory;
    uintptr_t queue_mapping;
    uintptr_t data_mapping;
    size_t data_size;
    bool inflight;
    bool responding;
    bool closing;
    uint32_t operation;
    int64_t deadline;
    int64_t probe_at;
    struct aether_message response;
};

static struct block_service services[DEVICE_LIMIT];
static struct connection connections[CONNECTION_LIMIT];
static uint32_t page_size;

static void release_buffer(struct connection *connection) {
    if (connection->data_size != 0)
        (void)aether_unmap(0, connection->data_mapping, connection->data_size);
    if (connection->memory != 0)
        (void)aether_destroy_handle(connection->memory);
    connection->memory = 0;
    connection->data_size = 0;
}

static void close_connection(struct connection *connection) {
    release_buffer(connection);
    if (connection->queue_mapping != 0) {
        const struct aether_queue_header *header =
            (void *)connection->queue_mapping;
        (void)aether_unmap(0, connection->queue_mapping, header->mapping_size);
    }
    if (connection->channel != 0)
        (void)aether_destroy_handle(connection->channel);
    if (connection->queue != 0)
        (void)aether_destroy_handle(connection->queue);
    if (connection->reply != 0)
        (void)aether_destroy_handle(connection->reply);
    *connection = (struct connection){0};
}

static void respond(struct connection *connection, int result,
                    uint32_t length) {
    struct aether_block_control control = {
        .version = AETHER_BLOCK_VERSION,
        .operation = connection->operation,
        .status = result,
        .length = length,
        .sectors = connection->service->block.info.sectors,
        .flags =
            (connection->service->block.info.readonly ? AETHER_BLOCK_READONLY
                                                      : 0U) |
            (connection->service->block.info.flush ? AETHER_BLOCK_CAN_FLUSH
                                                   : 0U),
        .max_transfer = connection->service->block.info.max_transfer,
        .depth = 1};
    /* The session goes out with the answer that makes it, and with nothing
     * else. */
    bool handing_over = connection->operation == AETHER_BLOCK_CONNECT;
    connection->response.capability = handing_over ? connection->channel : 0;
    connection->response.rights = handing_over ? AMBUS_CHANNEL_RIGHTS : 0;
    memcpy(connection->response.control, &control, sizeof(control));
    connection->response.control_length = sizeof(control);
    connection->responding = true;
    connection->deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
}

static void completed(void *context, int result, void *data, uint32_t length) {
    struct connection *connection = context;
    if (result == AETHER_OK && connection->operation == AETHER_BLOCK_READ)
        memcpy((void *)connection->data_mapping, data, length);
    connection->inflight = false;
    release_buffer(connection);
    respond(connection, result, length);
}

static int create_connection(struct block_service *service,
                             aether_handle_t reply, uint64_t cookie) {
    unsigned int index = 0;
    while (index < CONNECTION_LIMIT && connections[index].service != NULL)
        ++index;
    if (index == CONNECTION_LIMIT)
        return AETHER_LIMIT;
    struct connection *connection = &connections[index];
    *connection = (struct connection){.service = service,
                                      .reply = reply,
                                      .operation = AETHER_BLOCK_CONNECT,
                                      .response = {.cookie = cookie}};
    int64_t handle = aether_queue_create(16);
    int result = handle < 0 ? (int)handle : AETHER_OK;
    if (result == AETHER_OK) {
        connection->queue = (uint64_t)handle;
        int64_t address = aether_queue_map(connection->queue, 0, 0);
        result = address < 0 ? (int)address : AETHER_OK;
        if (result == AETHER_OK)
            connection->queue_mapping = (uintptr_t)address;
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

/* Whether a queue is still one this driver listens on -- a service's, a
 * connection's or one the filesystem layer serves. */
static bool still_open(aether_handle_t queue) {
    for (unsigned int index = 0; index < DEVICE_LIMIT; ++index)
        if (services[index].mapping != 0 && services[index].queue == queue)
            return true;
    for (unsigned int index = 0; index < CONNECTION_LIMIT; ++index)
        if (connections[index].queue_mapping != 0 &&
            connections[index].queue == queue)
            return true;
    return blockserver_fs_listens(queue);
}

static void poll_endpoint(struct block_service *service, uint64_t cookie) {
    struct aether_completion completion;
    aether_handle_t capability;
    if (aether_queue_receive(service->queue, (void *)service->mapping,
                             &completion, &capability) != AETHER_OK)
        return;
    struct ambus_control bus;
    if (capability == 0 && ambus_decode(&completion, &bus) == AETHER_OK) {
        if (!service->registered && bus.operation == AMBUS_REGISTER &&
            completion.cookie == cookie) {
            if (bus.status != AETHER_OK) {
                const char message[] = "blockserver: registration failed";
                aether_log_panic(message, sizeof(message) - 1);
            }
            service->registered = true;
        }
        return;
    }
    struct aether_block_control control;
    int result = aether_block_decode(&completion, &control);
    if (completion.flags == AETHER_COMPLETION_CHANNEL) {
        if (result == AETHER_OK && control.operation == AETHER_BLOCK_CONNECT &&
            control.status == 0 && control.flags == 0 && control.sector == 0 &&
            control.length == 0 && control.sectors == 0 &&
            control.max_transfer == 0 && control.depth == 0) {
            result = create_connection(service, capability, completion.cookie);
            if (result == AETHER_OK)
                return;
        } else {
            result = AETHER_INVALID;
        }
        struct aether_block_control error = {.version = AETHER_BLOCK_VERSION,
                                             .operation = AETHER_BLOCK_CONNECT,
                                             .status = result};
        struct aether_message response = {.cookie = completion.cookie,
                                          .control_length = sizeof(error)};
        memcpy(response.control, &error, sizeof(error));
        (void)aether_channel_send(capability, &response);
    }
    if (capability != 0)
        (void)aether_destroy_handle(capability);
}

static void poll_connection(struct connection *connection, int64_t now) {
    if (connection->inflight)
        return;
    if (connection->responding) {
        int result =
            aether_channel_send(connection->reply, &connection->response);
        if (result == AETHER_BUSY &&
            aether_clock(AETHER_CLOCK_MONOTONIC) < connection->deadline)
            return;
        if (result != AETHER_OK || connection->closing) {
            close_connection(connection);
            return;
        }
        connection->responding = false;
        connection->response = (struct aether_message){0};
        connection->deadline =
            aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(60000000000);
    }
    struct aether_completion completion;
    aether_handle_t memory;
    int result = aether_queue_receive(connection->queue,
                                      (void *)connection->queue_mapping,
                                      &completion, &memory);
    if (result != AETHER_OK) {
        if (result != AETHER_BUSY) {
            close_connection(connection);
        } else if (now >= connection->probe_at) {
            connection->probe_at = now + INT64_C(1000000000);
            if (aether_channel_status(connection->reply) != AETHER_OK)
                close_connection(connection);
        }
        return;
    }
    connection->memory = memory;
    connection->response.cookie = completion.cookie;
    struct aether_block_control control = {0};
    result = aether_block_decode(&completion, &control);
    connection->operation = control.operation;
    if (result == AETHER_OK &&
        (control.status != 0 || control.flags != 0 || control.sectors != 0 ||
         control.max_transfer != 0 || control.depth != 0))
        result = AETHER_INVALID;
    bool data = control.operation == AETHER_BLOCK_READ ||
                control.operation == AETHER_BLOCK_WRITE;
    if (result == AETHER_OK &&
        (data ? completion.flags != AETHER_COMPLETION_MEMORY ||
                    control.length == 0 ||
                    control.length >
                        connection->service->block.info.max_transfer ||
                    control.length % 512 != 0 ||
                    completion.length != control.length ||
                    completion.offset % page_size != 0
              : memory != 0 || control.length != 0 || control.sector != 0))
        result = AETHER_INVALID;
    if (result == AETHER_OK && data) {
        size_t size =
            (control.length + page_size - 1U) & ~((size_t)page_size - 1U);
        int64_t buffer = aether_map_any(
            0, memory, completion.offset, size,
            AETHER_PROT_READ |
                (control.operation == AETHER_BLOCK_READ ? AETHER_PROT_WRITE
                                                        : 0U));
        result = buffer < 0 ? (int)buffer : AETHER_OK;
        if (result == AETHER_OK) {
            connection->data_mapping = (uintptr_t)buffer;
            connection->data_size = size;
        }
    }
    if (result == AETHER_OK) {
        if (data || control.operation == AETHER_BLOCK_FLUSH) {
            enum block_device_operation operation =
                control.operation == AETHER_BLOCK_READ    ? BLOCK_DEVICE_READ
                : control.operation == AETHER_BLOCK_WRITE ? BLOCK_DEVICE_WRITE
                                                          : BLOCK_DEVICE_FLUSH;
            result = block_device_submit(
                &connection->service->block, operation, control.sector,
                (void *)connection->data_mapping, (uint32_t)control.length,
                connection, completed);
            if (result == AETHER_OK) {
                connection->inflight = true;
                return;
            }
        } else if (control.operation == AETHER_BLOCK_CLOSE) {
            connection->closing = true;
        } else if (control.operation != AETHER_BLOCK_INFO) {
            result = AETHER_NOT_SUPPORTED;
        }
    }
    release_buffer(connection);
    respond(connection, result, 0);
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size < sizeof(*bootstrap) || bootstrap->devices == 0 ||
        bootstrap->endpoint == 0)
        return AETHER_INVALID;
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
        sizeof(kernel))
        return AETHER_INVALID;
    page_size = kernel.page_size;
    if (page_size != 4096)
        return AETHER_NOT_SUPPORTED;
    unsigned int count = 0;
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info info;
        int64_t copied = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                                &info, sizeof(info));
        if (copied == 0)
            break;
        if (copied != sizeof(info))
            return copied < 0 ? (int)copied : AETHER_INVALID;
        if (count == DEVICE_LIMIT)
            break;
        struct block_service *service = &services[count];
        int result =
            block_device_open(&service->block, bootstrap->devices, &info);
        if (result == AETHER_NOT_FOUND)
            continue;
        if (result != AETHER_OK)
            return result;
        uint64_t budget = kernel.total_pages * kernel.page_size / 64;
        if (budget < service->block.cache_limit)
            service->block.cache_limit = (size_t)budget;
        int64_t handle = aether_queue_create(32);
        if (handle < 0)
            return (int)handle;
        service->queue = (uint64_t)handle;
        int64_t endpoint = aether_queue_map(service->queue, 0, 0);
        if (endpoint < 0)
            return (int)endpoint;
        service->mapping = (uintptr_t)endpoint;
        handle = aether_channel_create(service->queue);
        if (handle < 0)
            return (int)handle;
        service->channel = (uint64_t)handle;
        char name[] = "block/0";
        name[6] = (char)('0' + count);
        int64_t deadline =
            aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
        do {
            result = ambus_register(bootstrap->endpoint, service->channel, name,
                                    count + 1U);
            if (result == AETHER_BUSY)
                (void)aether_yield();
        } while (result == AETHER_BUSY &&
                 aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
        if (result != AETHER_OK)
            return result;
        result = blockserver_fs_attach(&service->block, bootstrap->endpoint,
                                       count, page_size);
        if (result != AETHER_OK)
            return result;
        ++count;
    }
    if (count == 0)
        return AETHER_OK;
    for (;;) {
        /* What this pass will wait on, read *before* the pass: a message that
         * arrives while the pass is running moves the tail, and a tail read
         * afterwards would be a wait that believes there is nothing new. */
        struct aether_queue_wait waits[WAIT_LIMIT] = {0};
        size_t live = 0;
        for (unsigned int index = 0; index < count; ++index) {
            if (services[index].mapping == 0)
                continue;
            const struct aether_queue_header *header =
                (void *)services[index].mapping;
            waits[live++] = (struct aether_queue_wait){
                services[index].queue, aether_queue_sequence(header)};
        }
        for (unsigned int index = 0; index < CONNECTION_LIMIT; ++index) {
            if (connections[index].queue_mapping == 0)
                continue;
            const struct aether_queue_header *header =
                (void *)connections[index].queue_mapping;
            waits[live++] = (struct aether_queue_wait){
                connections[index].queue, aether_queue_sequence(header)};
        }
        live += blockserver_fs_waits(waits + live, WAIT_LIMIT - live);
        for (unsigned int index = 0; index < count; ++index) {
            if (!services[index].block.failed)
                (void)block_device_poll(&services[index].block);
            poll_endpoint(&services[index], index + 1U);
        }
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        for (unsigned int index = 0; index < CONNECTION_LIMIT; ++index) {
            if (connections[index].service != NULL)
                poll_connection(&connections[index], now);
        }
        int result = blockserver_fs_poll();
        if (result != AETHER_OK)
            return result;
        /* The sleep is only taken when there is nothing outstanding, and that
         * is decided first: a request the device has not answered arrives on
         * the used ring and on no queue, so a loop that slept with one in
         * flight would sleep until something unrelated woke it. */
        bool busy = false;
        for (unsigned int index = 0; index < count; ++index)
            if (!services[index].block.failed &&
                block_device_busy(&services[index].block))
                busy = true;
        for (unsigned int index = 0; index < CONNECTION_LIMIT; ++index)
            if (connections[index].service != NULL &&
                connections[index].inflight)
                busy = true;
        if (busy || live == 0)
            continue;
        /* The pass may have ended a connection or a session, and waiting on a
         * queue that is gone is waiting for a message that can never come. */
        size_t kept = 0;
        for (size_t index = 0; index < live; ++index)
            if (still_open(waits[index].queue))
                waits[kept++] = waits[index];
        if (kept != 0)
            (void)aether_wait_queues(
                waits, kept,
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + POLL_INTERVAL);
    }
}
