#include "config.h"
#include "aether.h"
#include <aether/input.h>
#include <linux/input-event-codes.h>
#include <port-ipc.h>
#include <stdlib.h>
#include <unistd.h>

struct input_device {
    struct wl_list link;
    uint32_t index;
    struct aether_input_device caps;
    bool keyboard, pointer, absolute, moved;
    struct weston_coord delta;
    uint32_t pressed[AETHER_INPUT_WORDS(AETHER_INPUT_KEY_BITS)];
};

struct input_session {
    struct device_session session;
    struct device_lane *lane;
    struct weston_seat *seat;
    struct wl_event_source *source;
    struct wl_list devices;
    int fd;
};

static bool bit(const uint32_t *bits, unsigned code) {
    return (bits[code / 32] >> (code % 32)) & 1;
}

static struct input_device *discover(struct input_session *input,
                                     uint32_t index) {
    struct input_device *dev = calloc(1, sizeof(*dev));
    if (!dev)
        return NULL;
    dev->index = index;
    if (input_describe(&input->session, index, &dev->caps)) {
        free(dev);
        return NULL;
    }
    bool keyboard = false;
    for (unsigned k = 1; k < BTN_MISC; ++k)
        keyboard |= bit(dev->caps.keybits, k);
    if (keyboard)
        dev->keyboard = weston_seat_init_keyboard(input->seat, NULL) == 0;
    dev->absolute =
        bit(dev->caps.absbits, ABS_X) && bit(dev->caps.absbits, ABS_Y);
    if (dev->absolute || bit(dev->caps.evbits, EV_REL) ||
        bit(dev->caps.keybits, BTN_LEFT))
        dev->pointer = weston_seat_init_pointer(input->seat) == 0;
    wl_list_insert(&input->devices, &dev->link);
    return dev;
}

static void key_event(struct input_device *dev, struct weston_input_event base,
                      unsigned code, int value) {
    if (code >= AETHER_INPUT_KEY_BITS || value == 2 ||
        bit(dev->pressed, code) == !!value)
        return;
    dev->pressed[code / 32] ^= UINT32_C(1) << (code % 32);
    if (dev->pointer && code >= BTN_MOUSE && code < BTN_JOYSTICK) {
        notify_button(&(struct weston_pointer_button_event){
            .base = base,
            .button = code,
            .button_state = value ? WL_POINTER_BUTTON_STATE_PRESSED
                                  : WL_POINTER_BUTTON_STATE_RELEASED});
    } else if (dev->keyboard) {
        notify_key(&(struct weston_key_event){
            .base = base,
            .key = code,
            .key_state = value ? WL_KEYBOARD_KEY_STATE_PRESSED
                               : WL_KEYBOARD_KEY_STATE_RELEASED,
            .key_update_state = STATE_UPDATE_AUTOMATIC});
    }
}

static void reset(struct input_device *dev, struct weston_input_event base) {
    for (unsigned k = 0; k < AETHER_INPUT_KEY_BITS; ++k)
        if (bit(dev->pressed, k))
            key_event(dev, base, k, 0);
    dev->delta = weston_coord(0, 0);
}

static double normalized(struct aether_input_absinfo *axis) {
    double range = (double)axis->maximum - axis->minimum;
    return range > 0 ? ((double)axis->value - axis->minimum) / range : 0;
}

static void flush_motion(struct input_session *input, struct input_device *dev,
                         struct weston_input_event base) {
    if (!dev->pointer || !dev->moved)
        return;
    dev->moved = false;
    if (dev->absolute) {
        struct wl_list *outputs = &input->seat->compositor->output_list;
        if (!wl_list_empty(outputs)) {
            struct weston_output *out =
                wl_container_of(outputs->next, out, link);
            struct weston_pointer_motion_event motion = {
                .base = base, .mask = WESTON_POINTER_MOTION_ABS};
            motion.abs.c =
                weston_coord(out->pos.c.x + normalized(&dev->caps.abs[ABS_X]) *
                                                (out->width - 1),
                             out->pos.c.y + normalized(&dev->caps.abs[ABS_Y]) *
                                                (out->height - 1));
            notify_motion(&motion);
        }
    } else if (dev->delta.x || dev->delta.y) {
        notify_motion(&(struct weston_pointer_motion_event){
            .base = base,
            .mask =
                WESTON_POINTER_MOTION_REL | WESTON_POINTER_MOTION_REL_UNACCEL,
            .rel = dev->delta,
            .rel_unaccel = dev->delta});
        dev->delta = weston_coord(0, 0);
    }
}

/* An overflow affects a whole subscription. A release may have been lost on
 * a different device from the first sample that fits again. */
static void resync(struct input_session *input,
                   struct weston_input_event base) {
    struct input_device *dev;
    wl_list_for_each(dev, &input->devices, link) {
        if (input_describe(&input->session, dev->index, &dev->caps)) {
            reset(dev, base);
            continue;
        }
        dev->delta = weston_coord(0, 0);
        dev->moved = dev->absolute;
        flush_motion(input, dev, base);
        for (unsigned k = 0; k < AETHER_INPUT_KEY_BITS; ++k)
            key_event(dev, base, k, bit(dev->caps.pressed, k));
        if (dev->pointer)
            notify_pointer_frame(input->seat);
    }
}

static void dispatch(struct input_session *input, struct input_device *dev,
                     const struct aether_input_sample *sample) {
    const struct aether_input_event *ev = &sample->event;
    struct weston_input_event base = {
        .seat = input->seat, .ts = {ev->seconds, ev->microseconds * 1000L}};
    if (ev->type == EV_KEY) {
        /* Apply motion from this report before picking a button target. */
        flush_motion(input, dev, base);
        key_event(dev, base, ev->code, ev->value);
        return;
    }
    if (!dev->pointer)
        return;
    if (ev->type == EV_REL) {
        switch (ev->code) {
        case REL_X:
            dev->delta.x += ev->value;
            dev->moved = true;
            break;
        case REL_Y:
            dev->delta.y += ev->value;
            dev->moved = true;
            break;
        case REL_WHEEL:
        case REL_HWHEEL: {
            flush_motion(input, dev, base);
            bool vertical = ev->code == REL_WHEEL;
            int steps =
                vertical && ev->value != INT32_MIN ? -ev->value : ev->value;
            notify_axis_source(input->seat, WL_POINTER_AXIS_SOURCE_WHEEL);
            notify_axis(&(struct weston_pointer_axis_event){
                .base = base,
                .axis = vertical ? WL_POINTER_AXIS_VERTICAL_SCROLL
                                 : WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                .value = steps * 10.0,
                .has_discrete = true,
                .discrete = steps});
            break;
        }
        }
    } else if (ev->type == EV_ABS && ev->code < AETHER_INPUT_ABS_BITS) {
        dev->caps.abs[ev->code].value = ev->value;
        dev->moved |= ev->code == ABS_X || ev->code == ABS_Y;
    } else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
        flush_motion(input, dev, base);
        notify_pointer_frame(input->seat);
    }
}

static int deliver(int fd, uint32_t mask, void *data) {
    struct input_session *input = data;
    void *bytes;
    size_t available;
    bool lost = false;
    while (!device_span(input->lane, &bytes, &available)) {
        const struct aether_input_sample *samples = bytes;
        if (available < sizeof(*samples) || available % sizeof(*samples))
            return -1;
        for (size_t i = 0; i < available / sizeof(*samples); i++) {
            lost |= (samples[i].flags & AETHER_INPUT_LOST) != 0;
            struct input_device *dev;
            wl_list_for_each(dev, &input->devices,
                             link) if (dev->index == samples[i].device) break;
            if (&dev->link == &input->devices)
                dev = discover(input, samples[i].device);
            if (dev)
                dispatch(input, dev, &samples[i]);
        }
        if (device_advance(input->lane, available))
            return -1;
    }
    if (lost) {
        struct weston_input_event base = {.seat = input->seat};
        clock_gettime(CLOCK_MONOTONIC, &base.ts);
        resync(input, base);
    }
    return 0;
}

void aether_input_detach(void *data) {
    struct input_session *input = data;
    if (input->source)
        wl_event_source_remove(input->source);
    if (input->fd >= 0)
        close(input->fd);
    struct input_device *dev, *next;
    struct weston_input_event event = {.seat = input->seat};
    clock_gettime(CLOCK_MONOTONIC, &event.ts);
    wl_list_for_each_safe(dev, next, &input->devices, link) {
        reset(dev, event);
        if (dev->keyboard)
            weston_seat_release_keyboard(input->seat);
        if (dev->pointer)
            weston_seat_release_pointer(input->seat);
        wl_list_remove(&dev->link);
        free(dev);
    }
    device_disconnect(&input->session);
    free(input);
}

void *aether_input_attach(void *data, const char *name,
                          aether_handle_t endpoint) {
    struct aether_backend *backend = data;
    struct input_session *input = calloc(1, sizeof(*input));
    if (!input)
        return NULL;
    input->seat = &backend->seat;
    input->fd = -1;
    wl_list_init(&input->devices);
    struct device_rpc count = {.method = AETHER_INPUT_COUNT};
    if (device_connect_at(&input->session, endpoint, AETHER_INPUT_VERSION,
                          AETHER_INPUT_EVENTS, 0) ||
        device_control(&input->session, &count) ||
        device_attach(&input->session, 0, DEVICE_FROM_DRIVER, AETHER_PAGE_SIZE,
                      &input->lane))
        goto fail;
    for (uint64_t i = 0; i < count.arg[0] && i <= UINT32_MAX; ++i)
        discover(input, i);
    input->fd = port_lane_open(input->lane);
    if (input->fd < 0)
        goto fail;
    input->source = wl_event_loop_add_fd(
        wl_display_get_event_loop(backend->compositor->wl_display), input->fd,
        WL_EVENT_READABLE, deliver, input);
    if (!input->source)
        goto fail;
    weston_log("Input %s connected\n", name);
    return input;
fail:
    aether_input_detach(input);
    return NULL;
}
