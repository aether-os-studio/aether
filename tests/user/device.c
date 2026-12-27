#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/tty.h>

static int exercise(const struct aether_bootstrap *boot) {
    if (boot->devices || boot->ddi || boot->management || boot->initramfs)
        return AETHER_DENIED;
    struct device_session tty;
    int result = device_connect(&tty, boot->endpoint, "tty/0", TTY_PROTOCOL,
                                UINT64_C(1) << 63, 0);
    if (result != AETHER_NOT_SUPPORTED)
        return AETHER_FAULT;
    result = device_connect(&tty, boot->endpoint, "tty/0", TTY_PROTOCOL,
                            TTY_INPUT | TTY_OUTPUT, UINT64_C(1) << 63);
    if (result || tty.features != (TTY_INPUT | TTY_OUTPUT))
        return AETHER_FAULT;
    struct device_lane *input, *output;
    result = device_attach(&tty, TTY_INPUT, DEVICE_FROM_DRIVER, 1, &input);
    if (result)
        return result;
    if (device_attach(&tty, TTY_OUTPUT, DEVICE_FROM_DRIVER, 1, &output) !=
        AETHER_DENIED)
        return AETHER_FAULT;
    result = device_attach(&tty, TTY_OUTPUT, DEVICE_TO_DRIVER,
                           AETHER_PAGE_SIZE + 1, &output);
    if (result)
        return result;
    if (device_control(&tty, &(struct device_rpc){.method = TTY_CONFIGURE}) !=
        AETHER_DENIED)
        return AETHER_FAULT;
    struct device_rpc info = {.method = TTY_DESCRIBE};
    if (device_control(&tty, &info) || !info.arg[1] || !info.arg[2])
        return AETHER_FAULT;
    if (device_control(&tty, &(struct device_rpc){.method = TTY_FOCUS}))
        return AETHER_FAULT;
    void *data;
    size_t size;
    static const char prompt[] = "device: type a line\n";
    if (device_span(output, &data, &size) || size < sizeof(prompt))
        return AETHER_FAULT;
    memcpy(data, prompt, sizeof(prompt) - 1);
    if (device_advance(output, size + 1) != AETHER_INVALID ||
        device_advance(output, sizeof(prompt) - 1) ||
        device_control(&tty, &(struct device_rpc){.method = TTY_FLUSH}))
        return AETHER_FAULT;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    while ((result = device_span(input, &data, &size)) == AETHER_BUSY)
        if (device_wait(input, deadline))
            return AETHER_TIMED_OUT;
    if (result || size != 2 || memcmp(data, "a\n", size) ||
        device_advance(input, size))
        return AETHER_FAULT;
    if (device_detach(&tty, TTY_INPUT) || device_detach(&tty, TTY_OUTPUT) ||
        tty.lanes)
        return AETHER_FAULT;
    device_disconnect(&tty);
    return AETHER_OK;
}

int aether_main(const struct aether_bootstrap *boot) {
    int result = exercise(boot);
    if (result)
        return result;
    const char text[] =
        "device: negotiation, RPC, keyboard and shared lanes passed";
    return aether_log_print(AETHER_LOG_INFO, text, sizeof(text) - 1);
}
