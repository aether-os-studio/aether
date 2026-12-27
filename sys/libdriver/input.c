#include <aether/input.h>
#include <aether/syscall.h>

int input_describe(struct device_session *session, uint32_t index,
                   struct aether_input_device *description) {
    struct device_rpc rpc = {.method = AETHER_INPUT_DESCRIBE, .arg = {index}};
    struct device_cap result;
    int status = device_invoke(session, &rpc, NULL, &result);
    if (status)
        return status;
    if (!result.handle)
        return AETHER_INVALID;
    status = result.length == sizeof(*description)
                 ? aether_memory_read(result.handle, 0, description,
                                      sizeof(*description))
                 : AETHER_INVALID;
    (void)aether_destroy_handle(result.handle);
    return status;
}
