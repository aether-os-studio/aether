#ifndef AETHER_WIRELESS_H
#define AETHER_WIRELESS_H
#include <aether/ipc.h>

/* Generic netlink family number in Aether's socket namespace. Each Linux
 * library resolves the number in its own namespace at runtime. */
#define AETHER_WIFI_FAMILY 48
#define AETHER_WIFI_VERSION UINT32_C(0x574c0001)
#define AETHER_WIFI_SERVICE "net/wireless"
#define AETHER_WIFI_OPEN_ADMIN 1U
#define AETHER_WIFI_SEND_ADMIN 2U

enum aether_wifi_op {
    AETHER_WIFI_MAP = 1,
    AETHER_WIFI_UNMAP,
    AETHER_WIFI_REQUEST,
    AETHER_WIFI_CLOSE,
    AETHER_WIFI_REPLY,
    AETHER_WIFI_MULTICAST,
    AETHER_WIFI_FAMILY_INFO,
    AETHER_WIFI_MAPPED,
    AETHER_WIFI_REGISTER
};

struct aether_wifi_message {
    uint32_t version, operation, flags, port;
    uint64_t socket;
    uint32_t host_index, ifindex, phy, group;
    char name[16];
};

/* Returns a private reply channel or negative errno. */
int64_t aether_wireless_register(aether_handle_t requests);
int64_t aether_wifi_connect(aether_handle_t factory, aether_handle_t requests,
                            aether_handle_t queue,
                            const struct aether_queue_header *mapping);
int aether_wifi_send(aether_handle_t channel, struct aether_wifi_message msg,
                     const void *payload, size_t length);
int aether_wifi_decode(const struct aether_completion *c,
                       struct aether_wifi_message *msg);

#endif
