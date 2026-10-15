#include "netserver.h"
#include <aether/bpf.h>
#include <aether/string.h>

int net_filter_install(struct net_socket *socket, const void *bytes,
                       size_t size) {
    if (!ubpf_validate(bytes, size))
        return AETHER_INVALID;
    struct ubpf_instruction *owned = umalloc(size);
    if (owned == NULL)
        return AETHER_NO_MEMORY;
    memcpy(owned, bytes, size);
    ufree(socket->filter);
    socket->filter = owned;
    socket->filter_count = size / sizeof(*owned);
    return AETHER_OK;
}

static bool packet_read(const void *context, size_t offset, void *bytes,
                        size_t size) {
    return pbuf_copy_partial(context, bytes, (uint16_t)size,
                             (uint16_t)offset) == size;
}

uint32_t net_filter_run(const struct net_socket *socket,
                        const struct pbuf *packet) {
    return ubpf_run(socket->filter, socket->filter_count, packet->tot_len,
                    packet, packet_read);
}
