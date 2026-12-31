#include <aether/ambus.h>
#include <aether/block.h>
#include <aether/boot.h>
#include <aether/device-server.h>
#include <aether/format.h>
#include <aether/fs.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <blockfs.h>

/* One driver instance per parent volume. Requests within a volume are
 * serialized, so a metadata transaction owns the disk window until its
 * last callback. Other volumes have their own processes and queues. */
struct volume {
    struct blockfs fs;
    struct blockfs_request request;
    struct block_session disk;
    void *data;
    enum block_method method;
    uint64_t sector;
    uint32_t length;
    void *context;
    blockfs_io_done resume;
    int status;
    uint32_t completed;
};

static int stage(struct volume *v, enum block_method method, uint64_t sector,
                 uint32_t length, const void *data, void *context,
                 blockfs_io_done resume) {
    if (v->resume || length > v->disk.max_transfer)
        return AETHER_INVALID;
    if (method == BLOCK_COMMIT_SECTORS)
        memcpy(v->data, data, length);
    v->method = method;
    v->sector = sector;
    v->length = length;
    v->context = context;
    v->resume = resume;
    return AETHER_OK;
}

static int fetch(void *disk, uint64_t sector, uint32_t length, void *context,
                 blockfs_io_done resume) {
    return stage(disk, BLOCK_FETCH_SECTORS, sector, length, NULL, context,
                 resume);
}

static int commit(void *disk, uint64_t sector, uint32_t length,
                  const void *bytes, void *context, blockfs_io_done resume) {
    return stage(disk, BLOCK_COMMIT_SECTORS, sector, length, bytes, context,
                 resume);
}

static int sync(void *disk, void *context, blockfs_io_done resume) {
    return stage(disk, BLOCK_SYNC, 0, 0, NULL, context, resume);
}

static void finished(void *context, int status, uint32_t length) {
    struct volume *v = context;
    v->status = status;
    v->completed = length;
}

/* A callback stages the next operation. Never recurse down a file's
 * indirect block chain or back into the request dispatcher. */
static int run(struct volume *v, int status) {
    if (status)
        return status;
    while (v->resume) {
        blockfs_io_done resume = v->resume;
        v->resume = NULL;
        status = block_transfer(&v->disk, v->method, v->sector, 0, v->length);
        resume(v->context, status, v->data, status ? 0 : v->length);
    }
    return v->request.busy ? AETHER_FAULT : v->status;
}

static int attach(struct device_peer *peer, uint32_t key,
                  enum device_direction direction, size_t capacity) {
    (void)peer;
    (void)capacity;
    return key == AETHER_FS_DATA && direction == DEVICE_WINDOW ? AETHER_OK
                                                               : AETHER_INVALID;
}

static int command(struct device_peer *peer, struct device_rpc *rpc,
                   const struct device_cap *offer, struct device_cap *result) {
    (void)result;
    if (offer->handle || rpc->arg[2] > SIZE_MAX || rpc->arg[3] > UINT32_MAX ||
        rpc->arg[4] > UINT32_MAX)
        return AETHER_INVALID;
    if (rpc->method >= AETHER_FS_CREATE && !(peer->features & AETHER_FS_MUTATE))
        return AETHER_DENIED;
    struct volume *v = peer->service;
    size_t start = (size_t)rpc->arg[2];
    uint32_t length = (uint32_t)rpc->arg[3];
    void *data = NULL;
    if (length) {
        data = device_window(device_lane_find(peer->lanes, AETHER_FS_DATA),
                             start, length);
        if (!data)
            return AETHER_INVALID;
    } else if (start)
        return AETHER_INVALID;
    int status =
        blockfs_start(&v->fs, &v->request, rpc->method, rpc->arg[0],
                      rpc->arg[1], (uint32_t)rpc->arg[4], (uint32_t)rpc->arg[5],
                      (uint32_t)(rpc->arg[5] >> 32), data, length, finished, v);
    status = run(v, status);
    rpc->arg[0] = status ? 0 : v->completed;
    return status;
}

static int serve(struct volume *v, aether_handle_t bus) {
    uint64_t features = v->disk.device.features;
    const struct device_ops ops = {
        .protocol = AETHER_FS_PROTOCOL,
        .features = (features & BLOCK_COMMIT) ? AETHER_FS_MUTATE : 0,
        .attach = attach,
        .control = command};
    char name[AMBUS_NAME_SIZE], aliases[2][AMBUS_NAME_SIZE];
    aether_block_name(name, "fs", v->disk.identifier,
                      (features & BLOCK_STABLE_ID) != 0);
    usnprintf(aliases[0], sizeof(aliases[0]), "fs/%u", v->disk.index);
    /* The filesystem UUID belongs to the volume, independently of how
     * its disk is enumerated or which partition it occupies. */
    const uint8_t *uuid = v->fs.superblock + 104;
    size_t alias_count = 1;
    if (memcmp(uuid, (const uint8_t[16]){0}, 16))
        aether_block_name(aliases[alias_count++], "volume", uuid, true);
    struct device_server server;
    int status = device_server_open(&server, bus, name, &ops);
    if (status)
        return status;
    server.context = v;
    size_t advertised = 0;
    while (!status && !aether_channel_status(v->disk.device.channel)) {
        status = device_server_poll(&server);
        while (!status && server.registered && advertised < alias_count) {
            status = ambus_register(bus, server.port.channel,
                                    aliases[advertised], 2 + advertised);
            if (status == AETHER_BUSY) {
                status = AETHER_OK;
                break;
            }
            if (!status)
                ++advertised;
        }
        if (!status)
            status = device_server_wait(
                &server, (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                             UINT64_C(250000000));
    }
    while (advertised)
        (void)ambus_unregister(bus, server.port.channel, aliases[--advertised],
                               0);
    (void)ambus_unregister(bus, server.port.channel, name, 0);
    device_server_close(&server);
    return status;
}

int aether_main(const struct aether_bootstrap *boot) {
    if (boot->argument_count != 2 || !boot->endpoint || boot->devices)
        return AETHER_INVALID;
    const char *const *args = (void *)(uintptr_t)boot->argv;
    struct volume *v = ucalloc(1, sizeof(*v));
    if (!v)
        return AETHER_NO_MEMORY;
    int status = block_connect(&v->disk, boot->endpoint, args[1], 0);
    if (!status) {
        uint64_t features = v->disk.device.features;
        v->data = device_window(v->disk.window, 0, v->disk.max_transfer);
        status =
            blockfs_mount(&v->fs, &v->request, fetch,
                          (features & BLOCK_COMMIT) ? commit : NULL,
                          (features & BLOCK_BARRIER) ? sync : NULL, v,
                          v->disk.sectors, v->disk.max_transfer, finished, v);
        status = run(v, status);
        if (!status)
            status = serve(v, boot->endpoint);
        device_disconnect(&v->disk.device);
    }
    ufree(v->fs.group);
    ufree(v);
    return status;
}
