/* An input service that goes away: it registers, describes one device, then
 * gives its queue up, so the server lets the device and its node go. */

#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/input.h>
#include <aether/string.h>
#include <aether/syscall.h>

#define REPLY_BYTES 4096U

/* How long the service stays after describing its device, so the services
 * going away are reported in the order the boot started them. */
#define LINGER INT64_C(2000000000)

#define REPLY_RIGHTS                                                           \
    (AETHER_RIGHT_READ | AETHER_RIGHT_MAP | AETHER_RIGHT_DUPLICATE |           \
     AETHER_RIGHT_TRANSFER)

/* What the service says about the one device it has. */
static void answer(struct aether_message *response,
                   const struct aether_input_control *request) {
    struct aether_input_control control = *request;
    control.status = AETHER_NOT_SUPPORTED;
    control.length = 0;
    response->capability = 0;
    response->length = 0;
    response->rights = 0;
    if (request->operation == AETHER_INPUT_COUNT) {
        control.status = AETHER_OK;
        control.length = 1;
    } else if (request->operation == AETHER_INPUT_DESCRIBE &&
               request->device == 0) {
        int64_t memory = aether_memory_create(
            REPLY_BYTES, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0) {
            control.status = (int32_t)memory;
        } else {
            int64_t address =
                aether_map_any(0, (uint64_t)memory, 0, REPLY_BYTES,
                               AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (address < 0) {
                (void)aether_destroy_handle((aether_handle_t)memory);
                control.status = (int32_t)address;
            } else {
                struct aether_input_device *device = (void *)(uintptr_t)address;
                memset(device, 0, sizeof(*device));
                const char name[] = "inputgone's device";
                memcpy(device->name, name, sizeof(name) - 1);
                device->bustype = 0x19;
                device->keybits[0] = 1U;
                (void)aether_unmap(0, (uint64_t)address, REPLY_BYTES);
                control.status = AETHER_OK;
                control.length = sizeof(*device);
                response->capability = (uint64_t)memory;
                response->length = sizeof(*device);
                response->rights = REPLY_RIGHTS;
            }
        }
    }
    memcpy(response->control, &control, sizeof(control));
}

/* An answer goes out on the channel the request came in on, which is the
 * answer's own way back: BUSY means the caller has not made room yet. */
static int reply(aether_handle_t recipient, struct aether_message *response) {
    for (unsigned int attempt = 0; attempt < 1024U; ++attempt) {
        int result = aether_channel_send(recipient, response);
        if (result != AETHER_BUSY)
            return result;
        (void)aether_yield();
    }
    return AETHER_BUSY;
}

/* Stand still for a while, which is longer than the bus takes to read a
 * registration that has stopped answering as having gone. */
static void linger(void) {
    int64_t deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + LINGER;
    while (aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
        (void)aether_wait_queues(NULL, 0, (uint64_t)deadline);
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap->version != AETHER_BOOT_VERSION || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    int64_t queue = aether_queue_create(8);
    if (queue < 0)
        return (int)queue;
    int64_t address = aether_queue_map((uint64_t)queue, 0, 0);
    if (address < 0)
        return (int)address;
    const struct aether_queue_header *mapping = (void *)(uintptr_t)address;
    int64_t endpoint = aether_channel_create((uint64_t)queue);
    if (endpoint < 0)
        return (int)endpoint;
    int result;
    do {
        result = ambus_register(bootstrap->endpoint, (uint64_t)endpoint,
                                "input/0", 1);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY);
    if (result != AETHER_OK)
        return result;
    for (;;) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        result = aether_queue_receive((uint64_t)queue, mapping, &completion,
                                      &capability);
        if (result == AETHER_CLOSED)
            return AETHER_OK;
        if (result != AETHER_OK) {
            (void)aether_queue_wait(
                (uint64_t)queue, mapping,
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                    INT64_C(100000000));
            continue;
        }
        struct ambus_control bus;
        if (capability == 0 && ambus_decode(&completion, &bus) == AETHER_OK)
            continue;
        if (completion.flags == AETHER_COMPLETION_CHANNEL &&
            completion.control_length == sizeof(struct aether_input_control)) {
            struct aether_input_control request;
            memcpy(&request, completion.control, sizeof(request));
            struct aether_message response = {0};
            answer(&response, &request);
            response.cookie = completion.cookie;
            response.control_length = sizeof(struct aether_input_control);
            int sent = reply(capability, &response);
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            if (sent != AETHER_OK)
                return sent;
            if (request.operation == AETHER_INPUT_DESCRIBE) {
                const char left[] =
                    "inputgone: the device was described and now goes away";
                (void)aether_log_print(AETHER_LOG_INFO, left, sizeof(left) - 1);
                linger();
                break;
            }
        } else if (capability != 0) {
            (void)aether_destroy_handle(capability);
        }
    }
    /* The queue goes with the program, and with it every channel to it: that
     * is what the bus reads as the service having been taken away. */
    (void)aether_destroy_handle((uint64_t)queue);
    return AETHER_OK;
}
