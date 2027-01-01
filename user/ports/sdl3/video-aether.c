#include "SDL_internal.h"
#include "video/SDL_sysvideo.h"
#include "events/SDL_keyboard_c.h"
#include "events/SDL_mouse_c.h"
#include "events/scancodes_linux.h"
#include <aether/ambus.h>
#include <aether/monitor.h>
#include <aether/input.h>
#include <aether/boot.h>
#include <aether/display.h>
#include <aether/libdevice.h>
#include <aether/syscall.h>
#include <limits.h>

struct SDL_VideoData {
    struct device_port reply;
    struct ambus_monitor monitor;
    struct input *inputs;
    aether_handle_t session;
    uint64_t cookie;
    uint64_t active;
    SDL_DisplayMode mode;
};

struct SDL_WindowData {
    uint64_t id;
    void *pixels;
    size_t size;
};

struct input {
    struct input **list, *next;
    struct device_session session;
    struct device_lane *lane;
};

static void *attach_input(void *context, const char *name,
                          aether_handle_t endpoint) {
    SDL_VideoData *v = context;
    struct input *input = SDL_calloc(1, sizeof(*input));
    if (!input)
        return NULL;
    if (device_connect_at(&input->session, endpoint, AETHER_INPUT_VERSION,
                          AETHER_INPUT_EVENTS, 0) ||
        device_attach(&input->session, 0, DEVICE_FROM_DRIVER, AETHER_PAGE_SIZE,
                      &input->lane)) {
        if (input->session.channel)
            device_disconnect(&input->session);
        SDL_free(input);
        return NULL;
    }
    input->list = &v->inputs;
    input->next = v->inputs;
    v->inputs = input;
    return input;
}

static void detach_input(void *object) {
    struct input *input = object;
    struct input **link = input->list;
    while (*link != input)
        link = &(*link)->next;
    *link = input->next;
    device_disconnect(&input->session);
    SDL_free(input);
}

static void dispatch_input(const struct aether_input_sample *sample) {
    const struct aether_input_event *ev = &sample->event;
    SDL_Window *window = SDL_GetMouseFocus();
    if (sample->flags & AETHER_INPUT_LOST)
        SDL_ResetKeyboard();
    if (ev->type == AETHER_INPUT_EV_KEY) {
        const Uint8 buttons[] = {SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT,
                                 SDL_BUTTON_MIDDLE, SDL_BUTTON_X1,
                                 SDL_BUTTON_X2};
        unsigned index = ev->code - 0x110u; /* evdev BTN_LEFT */
        if (window && index < SDL_arraysize(buttons))
            SDL_SendMouseButton(0, window, 0, buttons[index], ev->value != 0);
        else if (ev->code < SDL_arraysize(linux_scancode_table))
            SDL_SendKeyboardKey(0, 0, ev->code, linux_scancode_table[ev->code],
                                ev->value != 0);
    } else if (window && ev->type == AETHER_INPUT_EV_REL) {
        enum { REL_X = 0, REL_Y = 1, REL_HWHEEL = 6, REL_WHEEL = 8 };
        if (ev->code == REL_X || ev->code == REL_Y)
            SDL_SendMouseMotion(0, window, 0, true,
                                ev->code == REL_X ? ev->value : 0,
                                ev->code == REL_Y ? ev->value : 0);
        else if (ev->code == REL_HWHEEL || ev->code == REL_WHEEL)
            SDL_SendMouseWheel(
                0, window, 0, ev->code == REL_HWHEEL ? ev->value : 0,
                ev->code == REL_WHEEL ? ev->value : 0, SDL_MOUSEWHEEL_NORMAL);
    }
}

static void pump(SDL_VideoDevice *device) {
    SDL_VideoData *v = device->internal;
    if (aether_queue_pending(v->monitor.notices.mapping))
        ambus_monitor_refresh(&v->monitor);
    for (struct input *input = v->inputs; input; input = input->next) {
        void *bytes;
        size_t length;
        while (!device_span(input->lane, &bytes, &length)) {
            const struct aether_input_sample *samples = bytes;
            for (size_t i = 0; i < length / sizeof(*samples); ++i)
                dispatch_input(&samples[i]);
            if (device_advance(input->lane, length))
                break;
        }
    }
}

static int receive(SDL_VideoData *video, struct aether_display_control *control,
                   aether_handle_t *capability) {
    struct device_port *port = &video->reply;
    uint64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    for (;;) {
        struct aether_completion message;
        aether_handle_t received = 0;
        int status = aether_queue_receive(port->queue, port->mapping, &message,
                                          &received);
        if (status == AETHER_BUSY) {
            status = aether_queue_wait(port->queue, port->mapping, deadline);
            if (!status || status == AETHER_BUSY ||
                status == AETHER_INTERRUPTED)
                continue;
        }
        if (status)
            return status;
        if (message.cookie != video->cookie) {
            if (received)
                aether_destroy_handle(received);
            continue;
        }
        status = aether_display_decode(&message, control);
        if (!status)
            status = control->status;
        if (!status && capability) {
            if (!received)
                return AETHER_BAD_HANDLE;
            *capability = received;
        } else if (received) {
            aether_destroy_handle(received);
        }
        return status;
    }
}

static int request(SDL_VideoData *video, uint32_t operation,
                   const uint64_t args[AETHER_DISPLAY_SLOTS],
                   struct aether_display_control *control,
                   aether_handle_t *capability) {
    int status = aether_display_request(video->session, operation,
                                        ++video->cookie, args);
    return status ? status : receive(video, control, capability);
}

static bool display_error(int status) {
    return SDL_SetError("Aether display operation failed (%d)", status);
}

static bool init_video(SDL_VideoDevice *device) {
    SDL_VideoData *video = device->internal;
    int status = device_port_open(&video->reply);
    if (status)
        return display_error(status);
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    int64_t endpoint =
        ambus_resolve(boot->endpoint, "display/0", DEVICE_TIMEOUT_NS);
    if (endpoint == AETHER_TIMED_OUT || endpoint == AETHER_NOT_FOUND)
        endpoint =
            ambus_resolve(boot->endpoint, "display/simple", DEVICE_TIMEOUT_NS);
    if (endpoint < 0)
        return display_error((int)endpoint);
    status = aether_display_connect(endpoint, video->reply.channel,
                                    AETHER_DISPLAY_MASTER, ++video->cookie);
    struct aether_display_control control;
    if (!status)
        status = receive(video, &control, &video->session);
    aether_destroy_handle(endpoint);
    if (!status)
        status = request(video, AETHER_DISPLAY_INFO,
                         (uint64_t[AETHER_DISPLAY_SLOTS]){0}, &control, NULL);
    if (status)
        return display_error(status);
    uint64_t width = control.arguments[1], height = control.arguments[2];
    if (!width || !height || width > INT_MAX / 4 || height > INT_MAX)
        return display_error(AETHER_INVALID);
    video->mode = (SDL_DisplayMode){
        .w = (int)width, .h = (int)height, .format = SDL_PIXELFORMAT_XRGB8888};
    status = ambus_monitor_open(&video->monitor, boot->endpoint, "input/",
                                attach_input, detach_input, video);
    if (!status)
        status = ambus_monitor_refresh(&video->monitor);
    if (status)
        return SDL_SetError("Cannot discover input devices (%d)", status);
    return SDL_AddBasicVideoDisplay(&video->mode) != 0;
}

static void quit_video(SDL_VideoDevice *device) {
    SDL_VideoData *video = device->internal;
    if (video->monitor.notices.mapping)
        ambus_monitor_close(&video->monitor);
    if (video->session) {
        aether_display_request(video->session, AETHER_DISPLAY_CLOSE,
                               ++video->cookie,
                               (uint64_t[AETHER_DISPLAY_SLOTS]){0});
        aether_destroy_handle(video->session);
        video->session = 0;
    }
    device_port_close(&video->reply);
}

static void destroy_framebuffer(SDL_VideoDevice *device, SDL_Window *window) {
    SDL_VideoData *video = device->internal;
    SDL_WindowData *buffer = window->internal;
    if (!buffer)
        return;
    if (buffer->pixels)
        aether_unmap(0, (uintptr_t)buffer->pixels, buffer->size);
    struct aether_display_control control;
    if (buffer->id && buffer->id == video->active) {
        request(video, AETHER_DISPLAY_SCANOUT,
                (uint64_t[AETHER_DISPLAY_SLOTS]){0}, &control, NULL);
        video->active = 0;
    }
    if (buffer->id)
        request(video, AETHER_DISPLAY_DESTROY,
                (uint64_t[AETHER_DISPLAY_SLOTS]){buffer->id}, &control, NULL);
    SDL_free(buffer);
    window->internal = NULL;
}

static bool create_framebuffer(SDL_VideoDevice *device, SDL_Window *window,
                               SDL_PixelFormat *format, void **pixels,
                               int *pitch) {
    destroy_framebuffer(device, window);
    SDL_VideoData *video = device->internal;
    int width, height;
    if (!SDL_GetWindowSizeInPixels(window, &width, &height))
        return false;
    SDL_WindowData *buffer = SDL_calloc(1, sizeof(*buffer));
    if (!buffer)
        return false;
    window->internal = buffer;
    struct aether_display_control control;
    aether_handle_t memory = 0;
    uint64_t args[AETHER_DISPLAY_SLOTS] = {width, height,
                                           AETHER_DISPLAY_FORMAT_XRGB8888};
    int status = request(video, AETHER_DISPLAY_CREATE, args, &control, &memory);
    if (!status) {
        buffer->id = control.arguments[0];
        uint64_t stride = control.arguments[1];
        buffer->size = control.arguments[2];
        if (!buffer->id || stride > INT_MAX || stride < (uint64_t)width * 4 ||
            stride * height > buffer->size) {
            status = AETHER_INVALID;
        } else {
            int64_t address =
                aether_map_any(0, memory, 0, buffer->size,
                               AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (address < 0)
                status = (int)address;
            else {
                buffer->pixels = *pixels = (void *)(uintptr_t)address;
                *format = video->mode.format;
                *pitch = (int)stride;
            }
        }
        aether_destroy_handle(memory);
    }
    if (!status)
        return true;
    destroy_framebuffer(device, window);
    return display_error(status);
}

static bool update_framebuffer(SDL_VideoDevice *device, SDL_Window *window,
                               const SDL_Rect *rects, int count) {
    SDL_VideoData *video = device->internal;
    SDL_WindowData *buffer = window->internal;
    struct aether_display_control control;
    if (video->active != buffer->id) {
        int status = request(video, AETHER_DISPLAY_SCANOUT,
                             (uint64_t[AETHER_DISPLAY_SLOTS]){buffer->id},
                             &control, NULL);
        if (status)
            return display_error(status);
        video->active = buffer->id;
    }
    for (int i = 0; i < count; ++i) {
        const SDL_Rect *r = rects + i;
        uint64_t args[AETHER_DISPLAY_SLOTS] = {buffer->id, r->x, r->y, r->w,
                                               r->h};
        int status =
            request(video, AETHER_DISPLAY_PRESENT, args, &control, NULL);
        if (status)
            return display_error(status);
    }
    return true;
}

static void free_video(SDL_VideoDevice *device) {
    SDL_free(device->internal);
    SDL_free(device);
}

static SDL_VideoDevice *create_video(void) {
    SDL_VideoDevice *device = SDL_calloc(1, sizeof(*device));
    if (!device)
        return NULL;
    device->internal = SDL_calloc(1, sizeof(SDL_VideoData));
    if (!device->internal) {
        SDL_free(device);
        return NULL;
    }
    device->device_caps = VIDEO_DEVICE_CAPS_FULLSCREEN_ONLY;
    device->VideoInit = init_video;
    device->VideoQuit = quit_video;
    device->PumpEvents = pump;
    device->CreateWindowFramebuffer = create_framebuffer;
    device->UpdateWindowFramebuffer = update_framebuffer;
    device->DestroyWindowFramebuffer = destroy_framebuffer;
    device->free = free_video;
    return device;
}

VideoBootStrap PRIVATE_bootstrap = {"aether", "Aether display", create_video,
                                    NULL, false};
