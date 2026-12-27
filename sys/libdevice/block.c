#include <aether/block.h>
#include <aether/string.h>

int block_connect(struct block_session *session, aether_handle_t bus,
                  const char *name, uint64_t required) {
    *session = (struct block_session){0};
    int status = device_connect(&session->device, bus, name, BLOCK_PROTOCOL,
                                required | BLOCK_FETCH,
                                BLOCK_COMMIT | BLOCK_BARRIER | BLOCK_STABLE_ID);
    if (status)
        return status;
    struct device_rpc rpc = {.method = BLOCK_GEOMETRY};
    status = device_control(&session->device, &rpc);
    if (!status && (!rpc.arg[0] || !rpc.arg[1] || rpc.arg[1] > UINT32_MAX ||
                    rpc.arg[1] % BLOCK_SECTOR_BYTES ||
                    rpc.arg[2] > UINT32_MAX || rpc.arg[3] > UINT32_MAX))
        status = AETHER_INVALID;
    if (!status) {
        session->sectors = rpc.arg[0];
        session->max_transfer = (uint32_t)rpc.arg[1];
        session->partition = (uint32_t)rpc.arg[2];
        session->index = (uint32_t)rpc.arg[3];
        memcpy(session->identifier, &rpc.arg[4], sizeof(session->identifier));
        status = device_attach(&session->device, BLOCK_DATA, DEVICE_WINDOW,
                               session->max_transfer, &session->window);
    }
    if (status)
        device_disconnect(&session->device);
    return status;
}

int block_transfer(struct block_session *session, enum block_method method,
                   uint64_t sector, uint32_t offset, uint32_t bytes) {
    if (method == BLOCK_SYNC) {
        if (sector || offset || bytes)
            return AETHER_INVALID;
    } else if ((method != BLOCK_FETCH_SECTORS &&
                method != BLOCK_COMMIT_SECTORS) ||
               !bytes || bytes > session->max_transfer ||
               bytes % BLOCK_SECTOR_BYTES ||
               !device_window(session->window, offset, bytes))
        return AETHER_INVALID;
    struct device_rpc rpc = {.method = method, .arg = {sector, offset, bytes}};
    int status = device_control(&session->device, &rpc);
    if (!status && rpc.arg[0] != bytes)
        status = AETHER_INVALID;
    return status;
}
