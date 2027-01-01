#ifndef AETHER_NATIVE_NET_H
#define AETHER_NATIVE_NET_H

#include <aether/libdevice.h>
#include <aether/net.h>

struct native_net {
    struct device_port reply;
    aether_handle_t channel, memory;
    uint8_t *bytes;
    size_t size;
    uint64_t cookie, owner;
    int failure;
    void (*event)(const struct aether_net_control *);
    void (*complete)(const struct aether_net_control *);
};

int native_net_open(struct native_net *, aether_handle_t bus,
                    size_t window_size);
void native_net_close(struct native_net *);
int native_net_call(struct native_net *, struct aether_net_control *,
                    aether_handle_t memory, uint64_t offset, size_t length);
int native_net_submit(struct native_net *, struct aether_net_control *);
int native_net_events(struct native_net *, uint64_t deadline);
#endif
