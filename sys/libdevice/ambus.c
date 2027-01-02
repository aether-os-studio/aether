#include <aether/ambus.h>
#include <aether/syscall.h>

extern void *memcpy(void *destination, const void *source, size_t length);

_Static_assert(sizeof(struct ambus_control) == AETHER_IPC_CONTROL_SIZE,
               "ambus control ABI");

void ambus_driver_name(char name[AMBUS_NAME_SIZE], uint64_t program) {
    const size_t prefix = sizeof(AMBUS_DRIVER_PREFIX) - 1;
    memcpy(name, AMBUS_DRIVER_PREFIX, prefix);
    char digits[sizeof("18446744073709551615") - 1];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + program % 10);
        program /= 10;
    } while (program);
    size_t at = prefix;
    while (count)
        name[at++] = digits[--count];
    name[at] = 0;
}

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
    if (operation != AMBUS_REGISTER && operation != AMBUS_UNREGISTER)
        return aether_channel_send(bus, &message);
    /* A concurrent publisher or a claim of the transferred channel can
     * briefly own the queue even when there is room for this registration. */
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
    int result;
    while ((result = aether_channel_send(bus, &message)) == AETHER_BUSY &&
           aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
        (void)aether_yield();
    return result;
}

int ambus_register(aether_handle_t bus, aether_handle_t endpoint,
                   const char *name, uint64_t cookie) {
    return request(bus, endpoint, name, cookie, AMBUS_REGISTER);
}

int ambus_lookup(aether_handle_t bus, aether_handle_t reply, const char *name,
                 uint64_t cookie) {
    return request(bus, reply, name, cookie, AMBUS_LOOKUP);
}

int ambus_lookup_owner(aether_handle_t bus, aether_handle_t reply,
                       const char *name, uint64_t cookie) {
    return request(bus, reply, name, cookie, AMBUS_LOOKUP_OWNER);
}

int ambus_watch(aether_handle_t bus, aether_handle_t notices,
                const char *prefix, uint64_t cookie) {
    return request(bus, notices, prefix, cookie, AMBUS_WATCH);
}

int ambus_unregister(aether_handle_t bus, aether_handle_t reply,
                     const char *name, uint64_t cookie) {
    return request(bus, reply, name, cookie, AMBUS_UNREGISTER);
}

int ambus_enumerate(aether_handle_t bus, aether_handle_t reply,
                    const char *prefix, const char *after, uint64_t cookie) {
    struct ambus_control control = {.version = AMBUS_VERSION,
                                    .operation = AMBUS_ENUMERATE};
    size_t length = 0;
    while (length < sizeof(control.name) && prefix[length] != 0)
        ++length;
    if (length == sizeof(control.name))
        return AETHER_INVALID;
    control.prefix_length = (uint32_t)length;
    const char *cursor = after != NULL && after[0] != 0 ? after : prefix;
    for (size_t i = 0; i < length; ++i)
        if (cursor[i] != prefix[i])
            return AETHER_INVALID;
    size_t count = 0;
    while (count < sizeof(control.name) && cursor[count] != 0)
        ++count;
    if (count == sizeof(control.name))
        return AETHER_INVALID;
    memcpy(control.name, cursor, count);
    struct aether_message message = {.capability = reply,
                                     .cookie = cookie,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(bus, &message);
}

int ambus_decode(const struct aether_completion *completion,
                 struct ambus_control *control) {
    if (completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != AMBUS_VERSION ||
        (control->operation != AMBUS_ENUMERATE && control->prefix_length != 0))
        return AETHER_NOT_SUPPORTED;
    size_t length = 0;
    while (length < sizeof(control->name) && control->name[length] != 0)
        ++length;
    return length < sizeof(control->name) &&
                   (control->operation != AMBUS_ENUMERATE ||
                    control->prefix_length <= length)
               ? AETHER_OK
               : AETHER_INVALID;
}
