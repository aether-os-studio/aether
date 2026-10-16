/* The bus protocol's two client calls, copied from `sys/libdriver/ambus.c`.

   The posix client asks the bus for the server's channel when the program was
   not handed one at start-up, so the resolution path is in the port whether or
   not a program uses it -- a ternary's two arms are both linked. The tree's
   own copy is not reachable from here: `build-glibc.sh` copies the driver's
   *headers* into the port and nothing else, which is enough for every other
   driver client and not for this one. It sits in the port directory instead,
   which means a change to `sys/libdriver/ambus.c` has to be carried over by
   hand -- the same cost the port's copies of `sys/libsys/*.c` have, except
   that those are re-copied by the script on every build and these are not. */

#include <aether/ambus.h>

extern void *memcpy(void *destination, const void *source, size_t length);

_Static_assert(sizeof(struct ambus_control) == AETHER_IPC_CONTROL_SIZE,
               "ambus control ABI");

static int request(aether_handle_t bus, aether_handle_t endpoint,
                   const char *name, uint64_t cookie, uint32_t operation) {
    struct ambus_control control = {.version = AMBUS_VERSION,
                                    .operation = operation};
    size_t length = 0;
    while (length < sizeof(control.name) && name[length] != 0)
        ++length;
    if (length == 0 || length == sizeof(control.name))
        return AETHER_INVALID;
    memcpy(control.name, name, length);
    struct aether_message message = {.capability = endpoint,
                                     .cookie = cookie,
                                     .control_length = sizeof(control),
                                     .rights = operation == AMBUS_REGISTER ||
                                                       operation == AMBUS_WATCH
                                                   ? AMBUS_CHANNEL_RIGHTS
                                                   : AETHER_RIGHT_WRITE};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(bus, &message);
}

int ambus_register(aether_handle_t bus, aether_handle_t endpoint,
                   const char *name, uint64_t cookie) {
    return request(bus, endpoint, name, cookie, AMBUS_REGISTER);
}

int ambus_lookup(aether_handle_t bus, aether_handle_t reply, const char *name,
                 uint64_t cookie) {
    return request(bus, reply, name, cookie, AMBUS_LOOKUP);
}

int ambus_watch(aether_handle_t bus, aether_handle_t notices,
                const char *prefix, uint64_t cookie) {
    return request(bus, notices, prefix, cookie, AMBUS_WATCH);
}

int ambus_decode(const struct aether_completion *completion,
                 struct ambus_control *control) {
    if (completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != AMBUS_VERSION || control->reserved != 0)
        return AETHER_NOT_SUPPORTED;
    size_t length = 0;
    while (length < sizeof(control->name) && control->name[length] != 0)
        ++length;
    return length < sizeof(control->name) ? AETHER_OK : AETHER_INVALID;
}
