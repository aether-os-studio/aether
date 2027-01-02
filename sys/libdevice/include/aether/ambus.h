#ifndef AETHER_AMBUS_H
#define AETHER_AMBUS_H

#include <aether/ipc.h>

#define AMBUS_VERSION 1U
#define AMBUS_NAME_SIZE 48
#define AMBUS_ACTIVATOR "bus/activate"
#define AMBUS_PUBLIC_TAG UINT64_C(0)
#define AMBUS_MANAGEMENT_TAG UINT64_C(1)
/* Applications can discover public services and publish session endpoints.
 * Device and platform registrations require the service channel. */
#define AMBUS_CLIENT_TAG UINT64_C(2)
#define AMBUS_DRIVER_TAG UINT64_C(3)
#define AMBUS_SESSION_PREFIX "session/"
#define AMBUS_USER_PREFIX AMBUS_SESSION_PREFIX "user/"
#define AMBUS_DRIVER_PREFIX "driver/"
#define AMBUS_CHANNEL_RIGHTS                                                   \
    (AETHER_RIGHT_WRITE | AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER)

/* `AMBUS_WATCH` names a prefix and carries the channel its notices go to.
 * `AMBUS_NOTICE` is that notice, naming the registration that changed. */
enum ambus_operation {
    AMBUS_REGISTER = 1,
    AMBUS_LOOKUP,
    AMBUS_PROBE,
    AMBUS_WATCH,
    AMBUS_NOTICE,
    AMBUS_UNREGISTER,
    AMBUS_ENUMERATE,
    /* Like lookup, with the registering program in the first eight bytes of
     * the reply's name field. */
    AMBUS_LOOKUP_OWNER,
    /* A lookup miss forwarded to the private bus driver. */
    AMBUS_DEMAND,
};

struct ambus_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t prefix_length;
    char name[AMBUS_NAME_SIZE];
};

int ambus_register(aether_handle_t bus, aether_handle_t endpoint,
                   const char *name, uint64_t cookie);
void ambus_driver_name(char name[AMBUS_NAME_SIZE], uint64_t program);
int ambus_register_driver(aether_handle_t bus, aether_handle_t endpoint,
                          uint64_t cookie);
int ambus_lookup(aether_handle_t bus, aether_handle_t reply, const char *name,
                 uint64_t cookie);
int ambus_lookup_owner(aether_handle_t bus, aether_handle_t reply,
                       const char *name, uint64_t cookie);
/* Returns the next name after `after` under `prefix`, in byte order. */
int ambus_enumerate(aether_handle_t bus, aether_handle_t reply,
                    const char *prefix, const char *after, uint64_t cookie);
int ambus_unregister(aether_handle_t bus, aether_handle_t reply,
                     const char *name, uint64_t cookie);
/* Notices about every name under `prefix` arrive on `notices`. */
int ambus_watch(aether_handle_t bus, aether_handle_t notices,
                const char *prefix, uint64_t cookie);
int ambus_decode(const struct aether_completion *completion,
                 struct ambus_control *control);
/* Asks the bus for a service and returns a channel to it, or a negative error.
 */
/* Resolve only the registration held by a specific program. A withdrawn
 * parent or a new owner of its name returns AETHER_NOT_FOUND. */
int64_t ambus_resolve_owned(aether_handle_t bus, const char *name,
                            uint64_t owner, uint64_t timeout_ns);
int64_t ambus_resolve(aether_handle_t bus, const char *name,
                      uint64_t timeout_ns);

#endif
