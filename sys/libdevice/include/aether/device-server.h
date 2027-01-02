#ifndef AETHER_DEVICE_SERVER_H
#define AETHER_DEVICE_SERVER_H

#include <aether/libdevice.h>

struct device_peer {
    struct device_peer *next;
    uint64_t tag, program, features;
    struct aether_identity identity;
    aether_handle_t reply;
    struct device_lane *lanes;
    void *service, *context;
    uint64_t cookie;
    uint32_t pending;
    bool closing;
};

/* A backend can keep its peer and mapped lanes until asynchronous I/O
 * completes. Return DEVICE_DEFERRED and call device_complete exactly once
 * from the server's event loop. Quiesce the backend before server_close. */
#define DEVICE_DEFERRED 1
int device_complete(struct device_peer *peer, int status,
                    struct device_rpc *rpc);

struct device_ops {
    uint32_t protocol;
    uint64_t features;
    int (*connect)(struct device_peer *peer);
    void (*disconnect)(struct device_peer *peer);
    int (*attach)(struct device_peer *peer, uint32_t key,
                  enum device_direction direction, size_t capacity);
    /* Input capability is borrowed for the call. A returned handle is
     * transferred to the framework even if delivery fails. */
    int (*control)(struct device_peer *peer, struct device_rpc *rpc,
                   const struct device_cap *offer, struct device_cap *result);
};

struct device_server {
    struct device_port port;
    const struct device_ops *ops;
    struct device_peer *peers;
    void *context;
    uint64_t serial;
    bool registered;
};

/* Pass a null name for a private endpoint distributed by the parent. */
int device_server_open(struct device_server *server, aether_handle_t bus,
                       const char *name, const struct device_ops *ops);
void device_server_close(struct device_server *server);
/* Dispatch ready requests, reclaim abandoned sessions, and return without
 * sleeping. A driver's event loop may wait on server->port.queue. */
int device_server_poll(struct device_server *server);
int device_server_wait(struct device_server *server, uint64_t deadline);
#endif
