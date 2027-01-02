#include "device.h"
#include "cache.h"
#include "partition.h"
#include <aether/ambus.h>
#include <aether/block.h>
#include <aether/boot.h>
#include <aether/ddi.h>
#include <aether/device-server.h>
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/wait-set.h>
#include <aether/usb-service.h>
#include <block/usb-msc/msc.h>

#define POLL_INTERVAL UINT64_C(1000000)

struct block_service {
    struct block_service *next;
    uint32_t index;
    bool published, alias_sent;
    struct block_identity identity;
    aether_handle_t bus;
    char name[AMBUS_NAME_SIZE], alias[AMBUS_NAME_SIZE];
    struct block_device block;
    struct block_service *disk;
    bool scanning, scanned, split;
    size_t partition_count;
    struct partition_entry *partitions;
    struct device_server server;
    struct device_ops ops;
};

static struct block_service *services;
static size_t cache_limit;
static uint32_t next_index;

static int attach(struct device_peer *peer, uint32_t key,
                  enum device_direction direction, size_t capacity) {
    (void)peer;
    return key == BLOCK_DATA && direction == DEVICE_WINDOW &&
                   capacity >= BLOCK_SECTOR_BYTES
               ? AETHER_OK
               : AETHER_INVALID;
}

struct transfer {
    struct device_peer *peer;
    uint32_t bytes;
    void *target;
};

static void completed(void *context, int status, void *data, uint32_t length) {
    struct transfer *io = context;
    if (!status && length != io->bytes)
        status = AETHER_FAULT;
    if (!status && io->target)
        memcpy(io->target, data, length);
    struct device_rpc reply = {.arg = {status ? 0 : length}};
    (void)device_complete(io->peer, status, &reply);
    ufree(io);
}

static int command(struct device_peer *peer, struct device_rpc *rpc,
                   const struct device_cap *offer, struct device_cap *out) {
    (void)out;
    if (offer->handle)
        return AETHER_INVALID;
    struct block_service *service = peer->service;
    const struct block_device_info *info = &service->block.info;
    uint64_t sector = rpc->arg[0], offset = rpc->arg[1], length = rpc->arg[2];
    enum block_device_operation op;
    switch (rpc->method) {
    case BLOCK_GEOMETRY:
        rpc->arg[0] = info->sectors;
        rpc->arg[1] = info->max_transfer;
        rpc->arg[2] = info->partition;
        rpc->arg[3] = service->index;
        memcpy(&rpc->arg[4], info->identifier, sizeof(info->identifier));
        return AETHER_OK;
    case BLOCK_FETCH_SECTORS:
        if (peer->identity.uid || !(peer->features & BLOCK_FETCH))
            return AETHER_DENIED;
        op = BLOCK_DEVICE_READ;
        break;
    case BLOCK_COMMIT_SECTORS:
        if (peer->identity.uid || !(peer->features & BLOCK_COMMIT))
            return AETHER_DENIED;
        op = BLOCK_DEVICE_WRITE;
        break;
    case BLOCK_SYNC:
        if (peer->identity.uid || !(peer->features & BLOCK_BARRIER))
            return AETHER_DENIED;
        if (sector || offset || length)
            return AETHER_INVALID;
        op = BLOCK_DEVICE_FLUSH;
        break;
    default:
        return AETHER_NOT_SUPPORTED;
    }
    void *data = NULL;
    if (op != BLOCK_DEVICE_FLUSH) {
        if (!length || length > info->max_transfer ||
            length % BLOCK_SECTOR_BYTES || offset > SIZE_MAX)
            return AETHER_INVALID;
        data = device_window(device_lane_find(peer->lanes, BLOCK_DATA),
                             (size_t)offset, (size_t)length);
        if (!data)
            return AETHER_INVALID;
    }
    struct transfer *io = umalloc(sizeof(*io));
    if (!io)
        return AETHER_NO_MEMORY;
    *io = (struct transfer){.peer = peer,
                            .bytes = (uint32_t)length,
                            .target = op == BLOCK_DEVICE_READ ? data : NULL};
    int status = block_device_submit(&service->block, op, sector,
                                     op == BLOCK_DEVICE_WRITE ? data : NULL,
                                     io->bytes, io, completed);
    if (status)
        ufree(io);
    return status ? status : DEVICE_DEFERRED;
}

static int publish(struct block_service *service, aether_handle_t bus) {
    if (next_index == UINT32_MAX)
        return AETHER_LIMIT;
    const struct block_device_info *info = &service->block.info;
    for (struct block_service *other = services; other; other = other->next)
        if (other != service && other->published &&
            !memcmp(other->block.info.identifier, info->identifier,
                    sizeof(info->identifier)))
            return AETHER_EXISTS;
    service->bus = bus;
    service->index = next_index++;
    aether_block_name(service->name, "block", info->identifier, info->stable);
    usnprintf(service->alias, sizeof(service->alias), "block/%u",
              service->index);
    service->ops = (struct device_ops){
        .protocol = BLOCK_PROTOCOL,
        .features = BLOCK_FETCH | (info->readonly ? 0 : BLOCK_COMMIT) |
                    (info->flush ? BLOCK_BARRIER : 0) |
                    (info->stable ? BLOCK_STABLE_ID : 0),
        .attach = attach,
        .control = command};
    int status =
        device_server_open(&service->server, bus, service->name, &service->ops);
    if (status)
        return status;
    service->server.context = service;
    service->published = true;
    const char message[] = "blockserver: block device ready";
    (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1U);
    return AETHER_OK;
}

static void remove_service(struct block_service *service) {
    for (struct block_service *other = services; other; other = other->next)
        if (other->disk == service) {
            partition_detach(&other->block);
            other->disk = NULL;
        }
    block_device_stop(&service->block);
    if (service->published) {
        aether_handle_t endpoint = service->server.port.channel;
        (void)ambus_unregister(service->bus, endpoint, service->name, 0);
        if (service->alias_sent)
            (void)ambus_unregister(service->bus, endpoint, service->alias, 0);
        device_server_close(&service->server);
        const char message[] = "blockserver: block device disconnected";
        (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1U);
    }
    ufree(service->partitions);
    ufree(service);
}

static void scanned(void *context, int result, void *data, uint32_t length) {
    struct block_service *service = context;
    service->scanning = false;
    service->scanned = true;
    if (result != AETHER_OK)
        return;
    size_t count =
        partition_parse(data, length, service->block.info.sectors, NULL, 0);
    if (count) {
        service->partitions = ucalloc(count, sizeof(*service->partitions));
        if (!service->partitions) {
            service->scanned = false;
            return;
        }
        service->partition_count =
            partition_parse(data, length, service->block.info.sectors,
                            service->partitions, count);
    }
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
    ufree(service->partitions);
    service->partitions = NULL;
    service->split = true;
    return AETHER_OK;
}

static int probe_disk(void *context, const char *name,
                      aether_handle_t endpoint) {
    (void)context;
    (void)name;
    struct block_service *service = ucalloc(1, sizeof(*service));
    if (!service)
        return AETHER_NO_MEMORY;
    int result = usb_msc_open(&service->block, endpoint);
    if (result) {
        ufree(service);
        return result;
    }
    if (cache_limit < service->block.cache_limit)
        service->block.cache_limit = cache_limit;
    service->next = services;
    services = service;
    return AETHER_OK;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap == NULL || bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size < sizeof(*bootstrap) || bootstrap->ddi == 0 ||
        bootstrap->endpoint == 0)
        return AETHER_INVALID;
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
        sizeof(kernel))
        return AETHER_INVALID;
    cache_limit = (size_t)(kernel.total_pages * kernel.page_size / 64);
    for (uint64_t ordinal = 0;; ++ordinal) {
        struct aether_device_info info;
        int probe = ddi_resource_at(ordinal, &info);
        if (probe == AETHER_NOT_FOUND)
            break;
        if (probe)
            return probe;
        struct block_service *service = ucalloc(1, sizeof(*service));
        if (service == NULL)
            return AETHER_NO_MEMORY;
        int result = block_device_open(&service->block, bootstrap->ddi, &info);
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
    struct ddi_discovery discovery;
    int result = ddi_subscribe(&discovery);
    if (result)
        return result;
    struct uwait_set waits = {0};
    for (;;) {
        result = ddi_discover(&discovery, probe_disk, NULL);
        if (result)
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
                result = device_server_poll(&service->server);
            if (result == AETHER_OK && service->server.registered)
                result = scan_partitions(service);
            if (result == AETHER_OK && service->server.registered &&
                !service->alias_sent) {
                result =
                    ambus_register(service->bus, service->server.port.channel,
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
        /* Build after polling. A pass can add or remove disks. */
        uwait_reset(&waits);
        result =
            uwait_add(&waits, discovery.notices.queue, AETHER_QUEUE_WAIT_NEXT);
        for (struct block_service *s = services; s && !result; s = s->next)
            if (s->published)
                result = uwait_add(&waits, s->server.port.queue,
                                   AETHER_QUEUE_WAIT_NEXT);
        if (result)
            return result;
        result =
            uwait_until(&waits, (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                    POLL_INTERVAL);
        if (result && result != AETHER_TIMED_OUT &&
            result != AETHER_INTERRUPTED)
            return result;
    }
}
