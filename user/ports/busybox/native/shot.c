#include "command.h"
#include <aether/ambus.h>
#include <aether/display.h>
#include <aether/format.h>

static int receive(struct device_port *port, uint32_t operation,
                   struct aether_display_control *reply,
                   aether_handle_t *handle) {
    struct aether_completion completion;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    int status;
    while ((status = aether_queue_receive(port->queue, port->mapping,
                                          &completion, handle)) ==
           AETHER_BUSY) {
        status = aether_queue_wait(port->queue, port->mapping, deadline);
        if (status && status != AETHER_BUSY)
            return status;
    }
    if (!status)
        status = aether_display_decode(&completion, reply);
    if (!status && reply->operation != operation)
        status = AETHER_INVALID;
    return status ? status : reply->status;
}

static int emit(aether_handle_t memory,
                const struct aether_display_control *reply) {
    uint64_t width = reply->arguments[0], height = reply->arguments[1];
    uint64_t stride = reply->arguments[2], format = reply->arguments[3];
    bool reversed = format == AETHER_DISPLAY_FORMAT_XBGR8888 ||
                    format == AETHER_DISPLAY_FORMAT_ABGR8888;
    if (!reversed && format != AETHER_DISPLAY_FORMAT_XRGB8888 &&
        format != AETHER_DISPLAY_FORMAT_ARGB8888)
        return AETHER_NOT_SUPPORTED;
    if (!width || !height || width > SIZE_MAX / 4 || stride < width * 4 ||
        height > SIZE_MAX / stride)
        return AETHER_INVALID;
    size_t length = (size_t)(stride * height);
    if (length > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
        return AETHER_LIMIT;
    length = (length + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    int64_t address = aether_map_any(0, memory, 0, length, AETHER_PROT_READ);
    if (address < 0)
        return (int)address;
    unsigned char *rgb = umalloc((size_t)width * 3);
    int status = rgb ? print("P6\n%llu %llu\n255\n", (unsigned long long)width,
                             (unsigned long long)height)
                     : AETHER_NO_MEMORY;
    for (size_t y = 0; y < (size_t)height && !status; ++y) {
        const unsigned char *row = (const void *)(uintptr_t)address;
        row += y * (size_t)stride;
        for (size_t x = 0; x < (size_t)width; ++x) {
            rgb[x * 3] = row[x * 4 + (reversed ? 0 : 2)];
            rgb[x * 3 + 1] = row[x * 4 + 1];
            rgb[x * 3 + 2] = row[x * 4 + (reversed ? 2 : 0)];
        }
        status = aether_output_write(&output, rgb, (size_t)width * 3);
    }
    ufree(rgb);
    (void)aether_unmap(0, (uintptr_t)address, length);
    return status;
}

static int capture(const char *name) {
    int64_t endpoint = ambus_resolve(boot->endpoint, name, DEVICE_TIMEOUT_NS);
    if (endpoint < 0)
        return (int)endpoint;
    struct device_port port = {0};
    int status = device_port_open(&port);
    aether_handle_t session = 0, memory = 0;
    struct aether_display_control reply;
    if (!status)
        status = aether_display_connect((aether_handle_t)endpoint, port.channel,
                                        AETHER_DISPLAY_RENDER, 1);
    if (!status)
        status = receive(&port, AETHER_DISPLAY_CONNECT, &reply, &session);
    if (!status)
        status = aether_display_request(session, AETHER_DISPLAY_CAPTURE, 2,
                                        (uint64_t[AETHER_DISPLAY_SLOTS]){0});
    if (!status)
        status = receive(&port, AETHER_DISPLAY_CAPTURE, &reply, &memory);
    if (!status)
        status = memory ? emit(memory, &reply) : AETHER_INVALID;
    if (memory)
        (void)aether_destroy_handle(memory);
    if (session) {
        (void)aether_display_request(session, AETHER_DISPLAY_CLOSE, 3,
                                     (uint64_t[AETHER_DISPLAY_SLOTS]){0});
        (void)aether_destroy_handle(session);
    }
    device_port_close(&port);
    (void)aether_destroy_handle((aether_handle_t)endpoint);
    return status;
}

int command(int argc, const char *const *argv) {
    if (argc > 2)
        return error("usage: shot [DISPLAY_SERVICE] > image.ppm",
                     AETHER_INVALID);
    const char *name = argc == 2 ? argv[1] : "display/0";
    int status = capture(name);
    if (argc == 1 &&
        (status == AETHER_NOT_FOUND || status == AETHER_TIMED_OUT)) {
        name = "display/simple";
        status = capture(name);
    }
    return status ? error(name, status) : AETHER_OK;
}
