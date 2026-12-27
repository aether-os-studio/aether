#include "device.h"
#include "cache.h"
#include "fs.h"
#include "partition.h"
#include <aether/ambus.h>
#include <aether/block.h>
#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/usb-service.h>
#include <block/usb-msc/msc.h>

#define WAIT_LIMIT AETHER_WAIT_MAX_QUEUES

#define POLL_INTERVAL UINT64_C(1000000)

struct block_service {
    struct block_service *next;
    unsigned int index;
    bool published, alias_sent;
    struct block_identity identity;
    aether_handle_t bus;
    char name[AMBUS_NAME_SIZE], alias[AMBUS_NAME_SIZE], source[AMBUS_NAME_SIZE];
    struct block_device block;
    /* The disk a partition is on; NULL for a disk. */
    struct block_service *disk;
    bool scanning, scanned, split;
    size_t partition_count;
    struct partition_entry partitions[PARTITION_LIMIT];
    aether_handle_t queue;
    aether_handle_t channel;
    uintptr_t mapping;
    bool registered;
};

struct connection {
    struct connection *next;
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

static struct block_service *services;
static struct connection *connections;
static uint32_t page_size;
static size_t cache_limit;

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
    if (connection->channel != 0) {
        (void)aether_channel_close(connection->channel);
        (void)aether_destroy_handle(connection->channel);
    }
    if (connection->queue != 0)
        (void)aether_destroy_handle(connection->queue);
    if (connection->reply != 0)
        (void)aether_destroy_handle(connection->reply);
    *connection = (struct connection){.next = connection->next};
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
        .sector = connection->service->block.info.partition,
        .depth = 1};
    if (connection->service->block.info.stable)
        control.flags |= AETHER_BLOCK_IDENTIFIED;
    memcpy(control.identifier, connection->service->block.info.identifier,
           sizeof(control.identifier));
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
    struct connection *connection = ucalloc(1, sizeof(*connection));
    if (connection == NULL)
        return AETHER_NO_MEMORY;
    connection->next = connections;
    connections = connection;
    connection->service = service;
    connection->reply = reply;
    connection->operation = AETHER_BLOCK_CONNECT;
    connection->response.cookie = cookie;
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
    for (struct block_service *service = services; service != NULL;
         service = service->next)
        if (service->mapping != 0 && service->queue == queue)
            return true;
    for (struct connection *connection = connections; connection != NULL;
         connection = connection->next)
        if (connection->queue_mapping != 0 && connection->queue == queue)
            return true;
    return blockserver_fs_listens(queue);
}

static int poll_endpoint(struct block_service *service, uint64_t cookie) {
    struct aether_completion completion;
    aether_handle_t capability;
    if (aether_queue_receive(service->queue, (void *)service->mapping,
                             &completion, &capability) != AETHER_OK)
        return AETHER_OK;
    struct ambus_control bus;
    if (capability == 0 && ambus_decode(&completion, &bus) == AETHER_OK) {
        if (!service->registered && bus.operation == AMBUS_REGISTER &&
            completion.cookie == cookie) {
            if (bus.status != AETHER_OK)
                return bus.status;
            if (memcmp(bus.name, service->name, sizeof(bus.name)) == 0) {
                service->registered = true;
                int result = blockserver_fs_attach(
                    &service->block, service->bus, service->index, page_size);
                if (result != AETHER_OK)
                    return result;
            }
        }
        return AETHER_OK;
    }
    struct aether_block_control control;
    int result = aether_block_decode(&completion, &control);
    if (completion.flags == AETHER_COMPLETION_CHANNEL) {
        if (result == AETHER_OK && control.operation == AETHER_BLOCK_CONNECT &&
            control.status == 0 && control.flags == 0 && control.sector == 0 &&
            control.length == 0 && control.sectors == 0 &&
            control.max_transfer == 0 && control.depth == 0 &&
            memcmp(control.identifier, (uint8_t[16]){0}, 16) == 0) {
            result = create_connection(service, capability, completion.cookie);
            if (result == AETHER_OK)
                return AETHER_OK;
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
    return AETHER_OK;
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
         control.max_transfer != 0 || control.depth != 0 ||
         memcmp(control.identifier, (uint8_t[16]){0}, 16) != 0))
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

static unsigned int next_index;

static int publish(struct block_service *service, aether_handle_t bus) {
    if (next_index == UINT32_MAX)
        return AETHER_LIMIT;
    for (struct block_service *other = services; other != NULL;
         other = other->next)
        if (other != service && other->published &&
            memcmp(other->block.info.identifier, service->block.info.identifier,
                   16) == 0)
            return AETHER_EXISTS;
    service->bus = bus;
    service->index = next_index++;
    aether_block_name(service->name, "block", service->block.info.identifier,
                      service->block.info.stable);
    int64_t handle = aether_queue_create(32);
    if (handle < 0)
        return (int)handle;
    service->queue = (aether_handle_t)handle;
    handle = aether_queue_map(service->queue, 0, 0);
    if (handle < 0)
        return (int)handle;
    service->mapping = (uintptr_t)handle;
    handle = aether_channel_create(service->queue);
    if (handle < 0)
        return (int)handle;
    service->channel = (aether_handle_t)handle;
    memcpy(service->alias, "block/", 6);
    char *name = service->alias;
    char digits[10];
    unsigned int value = service->index;
    size_t count = 0, at = 6;
    do {
        digits[count++] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value != 0);
    while (count != 0)
        name[at++] = digits[--count];
    name[at] = 0;
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
    int result;
    do {
        result = ambus_register(bus, service->channel, service->name,
                                (uint64_t)service->index + 1U);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY &&
             aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    if (result != AETHER_OK)
        return result;
    service->published = true;
    const char message[] = "blockserver: block device ready";
    (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1U);
    return AETHER_OK;
}

static void remove_service(struct block_service *service) {
    for (struct block_service *other = services; other != NULL;
         other = other->next)
        if (other->disk == service) {
            partition_detach(&other->block);
            other->disk = NULL;
        }
    if (service->published) {
        (void)ambus_unregister(service->bus, service->channel, service->name,
                               0);
        if (service->alias_sent)
            (void)ambus_unregister(service->bus, service->channel,
                                   service->alias, 0);
    }
    block_device_stop(&service->block);
    blockserver_fs_detach(&service->block);
    for (struct connection *connection = connections; connection != NULL;
         connection = connection->next)
        if (connection->service == service)
            close_connection(connection);
    if (service->channel != 0) {
        (void)aether_channel_close(service->channel);
        (void)aether_destroy_handle(service->channel);
    }
    if (service->mapping != 0) {
        const struct aether_queue_header *header = (void *)service->mapping;
        (void)aether_unmap(0, service->mapping, header->mapping_size);
    }
    if (service->queue != 0)
        (void)aether_destroy_handle(service->queue);
    if (service->published) {
        const char message[] = "blockserver: block device disconnected";
        (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1U);
    }
    ufree(service);
}

static void scanned(void *context, int result, void *data, uint32_t length) {
    struct block_service *service = context;
    service->scanning = false;
    service->scanned = true;
    if (result == AETHER_OK)
        service->partition_count =
            partition_parse(data, length, service->block.info.sectors,
                            service->partitions, PARTITION_LIMIT);
}

/* Read a published disk's partition table once, then serve each partition. */
static int scan_partitions(struct block_service *service) {
    if (service->disk != NULL || service->block.info.partition != 0 ||
        service->scanning || service->split)
        return AETHER_OK;
    if (!service->scanned) {
        uint64_t length = PARTITION_SCAN_BYTES;
        if (length > service->block.info.max_transfer)
            length = service->block.info.max_transfer & ~UINT64_C(511);
        if (length > service->block.info.sectors * 512U)
            length = service->block.info.sectors * 512U;
        int result =
            length == 0
                ? AETHER_OK
                : block_device_submit(&service->block, BLOCK_DEVICE_READ, 0,
                                      NULL, (uint32_t)length, service, scanned);
        /* A table that cannot be read is a disk without partitions. */
        service->scanning = result == AETHER_OK && length != 0;
        service->scanned = !service->scanning;
        return AETHER_OK;
    }
    for (size_t index = 0; index < service->partition_count; ++index) {
        struct block_service *partition = ucalloc(1, sizeof(*partition));
        if (partition == NULL)
            return AETHER_NO_MEMORY;
        int result = partition_open(&partition->block, &service->block,
                                    &service->partitions[index]);
        if (result != AETHER_OK) {
            ufree(partition);
            return result;
        }
        partition->disk = service;
        partition->next = services;
        services = partition;
    }
    if (service->partition_count != 0) {
        const char message[] = "blockserver: partitions found";
        (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1U);
    }
    service->split = true;
    return AETHER_OK;
}

struct discovery {
    aether_handle_t queue, reply, bus;
    uintptr_t mapping;
    uint64_t cookie;
    char cursor[AMBUS_NAME_SIZE];
    int64_t retry_at, deadline;
    bool pending;
};

/* Devices that are not mass storage, so their sessions are left alone. */
#define USB_IGNORED_LIMIT 64U
static char usb_ignored[USB_IGNORED_LIMIT][AMBUS_NAME_SIZE];
static size_t usb_ignored_count;

static int discover_usb(struct discovery *discovery, int64_t now) {
    if (!discovery->pending && now >= discovery->retry_at) {
        ++discovery->cookie;
        int result =
            ambus_enumerate(discovery->bus, discovery->reply, "usb/device/",
                            discovery->cursor, discovery->cookie);
        discovery->pending = result == AETHER_OK;
        discovery->deadline = now + INT64_C(1000000000);
        discovery->retry_at = now + INT64_C(100000000);
    }
    struct aether_completion completion;
    aether_handle_t capability = 0;
    int result = aether_queue_receive(
        discovery->queue, (void *)discovery->mapping, &completion, &capability);
    if (result == AETHER_BUSY) {
        if (now >= discovery->deadline)
            discovery->pending = false;
        return AETHER_OK;
    }
    if (result != AETHER_OK)
        return result;
    if (completion.cookie == discovery->cookie) {
        discovery->pending = false;
        struct ambus_control control;
        if (ambus_decode(&completion, &control) == AETHER_OK &&
            control.operation == AMBUS_ENUMERATE) {
            if (control.status == AETHER_OK && capability != 0 &&
                completion.flags == AETHER_COMPLETION_CHANNEL) {
                bool known = false;
                for (struct block_service *service = services; service != NULL;
                     service = service->next)
                    known |= memcmp(service->source, control.name,
                                    AMBUS_NAME_SIZE) == 0;
                for (size_t i = 0; i < usb_ignored_count; ++i)
                    known |= memcmp(usb_ignored[i], control.name,
                                    AMBUS_NAME_SIZE) == 0;
                result = AETHER_OK;
                if (!known) {
                    struct block_service *service =
                        ucalloc(1, sizeof(*service));
                    result = service == NULL
                                 ? AETHER_NO_MEMORY
                                 : usb_msc_open(&service->block, capability);
                    if (result == AETHER_OK) {
                        if (cache_limit < service->block.cache_limit)
                            service->block.cache_limit = cache_limit;
                        memcpy(service->source, control.name, AMBUS_NAME_SIZE);
                        service->next = services;
                        services = service;
                    } else {
                        ufree(service);
                        if (result == AETHER_NOT_FOUND &&
                            usb_ignored_count < USB_IGNORED_LIMIT)
                            memcpy(usb_ignored[usb_ignored_count++],
                                   control.name, AMBUS_NAME_SIZE);
                    }
                }
                if (result != AETHER_NO_MEMORY)
                    memcpy(discovery->cursor, control.name, AMBUS_NAME_SIZE);
                discovery->retry_at = now;
            } else if (control.status == AETHER_NOT_FOUND) {
                discovery->cursor[0] = 0;
                discovery->retry_at = now + INT64_C(1000000000);
            }
        }
    }
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    return AETHER_OK;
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
    cache_limit = (size_t)(kernel.total_pages * kernel.page_size / 64);
    for (uint64_t offset = 0;; offset += sizeof(struct aether_device_info)) {
        struct aether_device_info info;
        int64_t copied = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                                &info, sizeof(info));
        if (copied == 0)
            break;
        if (copied != sizeof(info))
            return copied < 0 ? (int)copied : AETHER_INVALID;
        struct block_service *service = ucalloc(1, sizeof(*service));
        if (service == NULL)
            return AETHER_NO_MEMORY;
        int result =
            block_device_open(&service->block, bootstrap->devices, &info);
        if (result != AETHER_OK) {
            ufree(service);
            if (result == AETHER_NOT_FOUND)
                continue;
            return result;
        }
        if (cache_limit < service->block.cache_limit)
            service->block.cache_limit = cache_limit;
        service->next = services;
        services = service;
    }
    struct discovery discovery = {.bus = bootstrap->endpoint};
    int64_t handle = aether_queue_create(16);
    if (handle < 0)
        return (int)handle;
    discovery.queue = (aether_handle_t)handle;
    handle = aether_queue_map(discovery.queue, 0, 0);
    if (handle < 0)
        return (int)handle;
    discovery.mapping = (uintptr_t)handle;
    handle = aether_channel_create(discovery.queue);
    if (handle < 0)
        return (int)handle;
    discovery.reply = (aether_handle_t)handle;
    for (;;) {
        struct aether_queue_wait waits[WAIT_LIMIT];
        const struct aether_queue_header *discovery_header =
            (void *)discovery.mapping;
        size_t live = 1;
        waits[0] = (struct aether_queue_wait){
            discovery.queue, aether_queue_sequence(discovery_header)};
        for (struct block_service *service = services;
             service != NULL && live < WAIT_LIMIT; service = service->next)
            if (service->mapping != 0) {
                const struct aether_queue_header *header =
                    (void *)service->mapping;
                waits[live++] = (struct aether_queue_wait){
                    service->queue, aether_queue_sequence(header)};
            }
        for (struct connection *connection = connections;
             connection != NULL && live < WAIT_LIMIT;
             connection = connection->next)
            if (connection->queue_mapping != 0) {
                const struct aether_queue_header *header =
                    (void *)connection->queue_mapping;
                waits[live++] = (struct aether_queue_wait){
                    connection->queue, aether_queue_sequence(header)};
            }
        live += blockserver_fs_waits(waits + live, WAIT_LIMIT - live);
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        int result = discover_usb(&discovery, now);
        if (result != AETHER_OK)
            return result;
        for (struct block_service **link = &services; *link != NULL;) {
            struct block_service *service = *link;
            result = block_device_poll(&service->block);
            if (result == AETHER_OK && !service->published) {
                result = block_device_ready(&service->block);
                /* A partition's identifier is derived from its disk's. */
                if (result == AETHER_OK && service->block.info.partition == 0)
                    result = block_device_identify(&service->identity,
                                                   &service->block);
                if (result == AETHER_OK)
                    result = publish(service, bootstrap->endpoint);
                else if (result == AETHER_BUSY)
                    result = AETHER_OK;
            }
            if (result == AETHER_OK && service->published)
                result = poll_endpoint(service, (uint64_t)service->index + 1U);
            if (result == AETHER_OK && service->registered)
                result = scan_partitions(service);
            if (result == AETHER_OK && service->registered &&
                !service->alias_sent) {
                result = ambus_register(service->bus, service->channel,
                                        service->alias, 0);
                service->alias_sent = result == AETHER_OK;
                if (result == AETHER_BUSY)
                    result = AETHER_OK;
            }
            if (result != AETHER_OK) {
                *link = service->next;
                remove_service(service);
                continue;
            }
            link = &service->next;
        }
        for (struct connection *connection = connections; connection != NULL;
             connection = connection->next)
            if (connection->service != NULL)
                poll_connection(connection, now);
        result = blockserver_fs_poll();
        if (result != AETHER_OK)
            return result;
        for (struct connection **link = &connections; *link != NULL;) {
            struct connection *connection = *link;
            if (connection->service == NULL) {
                *link = connection->next;
                ufree(connection);
            } else {
                link = &connection->next;
            }
        }
        bool busy = false;
        bool ready = false;
        for (struct block_service *service = services; service != NULL;
             service = service->next) {
            busy |= block_device_busy(&service->block);
            ready |= block_cache_busy(&service->block);
        }
        if (busy) {
            if (!ready)
                (void)aether_yield();
            continue;
        }
        size_t kept = 0;
        for (size_t index = 0; index < live; ++index)
            if (waits[index].queue == discovery.queue ||
                still_open(waits[index].queue))
                waits[kept++] = waits[index];
        (void)aether_wait_queues(
            waits, kept,
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + POLL_INTERVAL);
    }
}
