#ifndef AETHER_AMBUS_H
#define AETHER_AMBUS_H

#include <aether/ipc.h>

#define AMBUS_VERSION 1U
#define AMBUS_NAME_SIZE 48
#define AMBUS_PUBLIC_TAG UINT64_C(0)
#define AMBUS_MANAGEMENT_TAG UINT64_C(1)
#define AMBUS_CHANNEL_RIGHTS                                                   \
    (AETHER_RIGHT_WRITE | AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER)

enum ambus_operation { AMBUS_REGISTER = 1, AMBUS_LOOKUP, AMBUS_PROBE };

struct ambus_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t reserved;
    char name[AMBUS_NAME_SIZE];
};

int ambus_register(aether_handle_t bus, aether_handle_t endpoint,
                   const char *name, uint64_t cookie);
int ambus_lookup(aether_handle_t bus, aether_handle_t reply, const char *name,
                 uint64_t cookie);
int ambus_decode(const struct aether_completion *completion,
                 struct ambus_control *control);
/* Asks the bus for a service and returns a channel to it, or a negative error.
 */
int64_t ambus_resolve(aether_handle_t bus, const char *name,
                      uint64_t timeout_ns);

#endif
