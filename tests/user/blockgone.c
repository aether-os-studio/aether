/* A disk which disappears after the client has negotiated its data window. */
#include <aether/block.h>
#include <aether/boot.h>
#include <aether/device-server.h>
#include <aether/syscall.h>

static int geometry(struct device_peer *peer, struct device_rpc *rpc,
                    const struct device_cap *offer, struct device_cap *result) {
    (void)peer;
    (void)result;
    if (offer->handle || rpc->method != BLOCK_GEOMETRY)
        return AETHER_INVALID;
    rpc->arg[0] = 2048;
    rpc->arg[1] = AETHER_PAGE_SIZE;
    rpc->arg[4] = 1;
    return AETHER_OK;
}

static int attach(struct device_peer *peer, uint32_t key,
                  enum device_direction direction, size_t capacity) {
    (void)peer;
    return key == BLOCK_DATA && direction == DEVICE_WINDOW &&
                   capacity == AETHER_PAGE_SIZE
               ? AETHER_OK
               : AETHER_INVALID;
}

int aether_main(const struct aether_bootstrap *boot) {
    static const struct device_ops ops = {.protocol = BLOCK_PROTOCOL,
                                          .features =
                                              BLOCK_FETCH | BLOCK_STABLE_ID,
                                          .attach = attach,
                                          .control = geometry};
    struct device_server server;
    int status = device_server_open(&server, boot->endpoint, "block/0", &ops);
    while (!status) {
        status = device_server_poll(&server);
        if (status || (server.peers && server.peers->lanes))
            break;
        status = device_server_wait(&server, AETHER_WAIT_FOREVER);
    }
    if (!status)
        status =
            aether_wait_queues(NULL, 0,
                               (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                   UINT64_C(500000000));
    device_server_close(&server);
    return status;
}
