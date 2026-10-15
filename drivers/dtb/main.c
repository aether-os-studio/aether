#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/driver.h>
#include <aether/syscall.h>
#include <stdbool.h>

extern void *memcpy(void *destination, const void *source, size_t length);

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size != sizeof(*bootstrap) || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        sizeof(info))
        return AETHER_INVALID;
    uint64_t allocation =
        (info.dtb_size + info.page_size - 1) & ~((uint64_t)info.page_size - 1);
    int64_t memory =
        aether_memory_create(allocation, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;

    int64_t window = aether_map_any(0, (uint64_t)memory, 0, allocation,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0)
        return (int)window;
    for (uint64_t offset = 0; offset < info.dtb_size;) {
        uint64_t length = info.dtb_size - offset;
        if (length > AETHER_INFO_MAX_READ)
            length = AETHER_INFO_MAX_READ;
        int64_t copied =
            aether_get_kernel_info(AETHER_INFO_DTB, offset,
                                   (void *)((uint64_t)window + offset), length);
        if (copied <= 0)
            return copied < 0 ? (int)copied : AETHER_INVALID;
        offset += (uint64_t)copied;
    }
    int result = aether_unmap(0, (uint64_t)window, allocation);
    if (result != AETHER_OK)
        return result;
    int64_t queue = aether_queue_create(32);
    if (queue < 0)
        return (int)queue;
    int64_t mapping = aether_queue_map((uint64_t)queue, 0, 0);
    if (mapping < 0)
        return (int)mapping;
    int64_t channel = aether_channel_create((uint64_t)queue);
    if (channel < 0)
        return (int)channel;
    do {
        result = ambus_register(bootstrap->endpoint, (uint64_t)channel,
                                "platform/dtb", 1);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY);
    if (result != AETHER_OK)
        return result;
    aether_handle_t recipient = 0;
    bool registered = false;
    struct aether_message response = {0};
    int64_t deadline = 0;
    for (;;) {
        if (recipient != 0) {
            result = aether_channel_send(recipient, &response);
            if (result != AETHER_BUSY ||
                aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline) {
                (void)aether_destroy_handle(recipient);
                recipient = 0;
            }
        } else {
            struct aether_completion completion;
            aether_handle_t capability;
            result = aether_queue_receive((uint64_t)queue,
                                          (void *)(uintptr_t)mapping,
                                          &completion, &capability);
            if (result == AETHER_CLOSED)
                return AETHER_OK;
            if (result == AETHER_OK) {
                struct ambus_control bus;
                if (ambus_decode(&completion, &bus) == AETHER_OK &&
                    capability == 0) {
                    if (!registered && bus.operation == AMBUS_REGISTER &&
                        completion.cookie == 1) {
                        if (bus.status != AETHER_OK)
                            return bus.status;
                        registered = true;
                    }
                } else if (completion.flags == AETHER_COMPLETION_CHANNEL &&
                           completion.control_length ==
                               sizeof(struct aether_driver_control)) {
                    struct aether_driver_control control;
                    memcpy(&control, completion.control, sizeof(control));
                    control.status = control.version == AETHER_DRIVER_VERSION &&
                                             control.reserved == 0 &&
                                             control.operation == AETHER_DTB_GET
                                         ? AETHER_OK
                                         : AETHER_NOT_SUPPORTED;
                    control.size = info.dtb_size;
                    recipient = capability;
                    response = (struct aether_message){
                        .cookie = completion.cookie,
                        .control_length = sizeof(control)};
                    if (control.status == AETHER_OK) {
                        response.capability = (uint64_t)memory;
                        response.length = info.dtb_size;
                        response.rights = AETHER_RIGHT_READ | AETHER_RIGHT_MAP |
                                          AETHER_RIGHT_DUPLICATE |
                                          AETHER_RIGHT_TRANSFER;
                    }
                    memcpy(response.control, &control, sizeof(control));
                    deadline = aether_clock(AETHER_CLOCK_MONOTONIC) +
                               INT64_C(1000000000);
                } else if (capability != 0) {
                    (void)aether_destroy_handle(capability);
                }
            }
        }
        if (recipient != 0)
            (void)aether_yield();
        else
            (void)aether_queue_wait((uint64_t)queue, (void *)(uintptr_t)mapping,
                                    AETHER_WAIT_FOREVER);
    }
}
