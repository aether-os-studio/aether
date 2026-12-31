#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <weston/window.h>
#include "wsi/wsi.h"
#include <vulkan/vulkan_wayland.h>

static struct wsi_callbacks callbacks;
static struct display *display;
static struct window *window;
static struct widget *frame, *content;
static bool configured;

static void init_display(void) {
    display = display_create(NULL, NULL);
    if (!display) {
        fprintf(stderr, "Cannot connect to the Wayland display\n");
        exit(EXIT_FAILURE);
    }
}

static void fini_display(void) { display_destroy(display); }

static void key(struct window *w, struct input *input, uint32_t time,
                uint32_t code, uint32_t sym, enum wl_keyboard_key_state state,
                void *data) {
    callbacks.key_press(state == WL_KEYBOARD_KEY_STATE_PRESSED,
                        wsi_key_from_sym(sym));
}

static void close_window(void *data) { callbacks.exit(); }

static void layout(struct widget *widget, int32_t width, int32_t height,
                   void *data) {
    struct rectangle area;
    widget_get_allocation(widget, &area);
    widget_set_allocation(content, area.x, area.y, width, height);
}

static void resize(struct widget *widget, int32_t width, int32_t height,
                   void *data) {
    if (width > 0 && height > 0)
        callbacks.resize(width, height);
}

static void ready(struct widget *widget, void *data) { configured = true; }

static void init_window(const char *title, int width, int height,
                        bool fullscreen) {
    window = window_create(display);
    if (!window || !(frame = window_frame_create(window, NULL)) ||
        !(content =
              window_add_subsurface(window, NULL, SUBSURFACE_DESYNCHRONIZED))) {
        fprintf(stderr, "Cannot create the Wayland window\n");
        exit(EXIT_FAILURE);
    }
    window_set_title(window, title);
    window_set_appid(window, title);
    window_set_key_handler(window, key);
    window_set_close_handler(window, close_window);
    widget_set_resize_handler(frame, layout);
    widget_set_use_cairo(content, 0);
    widget_set_resize_handler(content, resize);
    widget_set_redraw_handler(content, ready);
    widget_schedule_resize(frame, 1, 1);
    widget_schedule_resize(frame, width, height);
    if (fullscreen)
        window_set_fullscreen(window, 1);
    /* The application draws only after the initial xdg configure has
     * been acknowledged. Subsequent pacing belongs to the swapchain. */
    while (!configured)
        if (display_dispatch(display, NULL) < 0)
            exit(EXIT_FAILURE);
}

static bool update_window(void) {
    return display_dispatch(display, &(struct timespec){0}) < 0;
}

static void fini_window(void) {
    widget_destroy(content);
    widget_destroy(frame);
    window_destroy(window);
}

static void set_callbacks(struct wsi_callbacks cb) { callbacks = cb; }

static bool create_surface(VkInstance instance, VkSurfaceKHR *surface) {
    PFN_vkCreateWaylandSurfaceKHR create =
        (PFN_vkCreateWaylandSurfaceKHR)vkGetInstanceProcAddr(
            instance, "vkCreateWaylandSurfaceKHR");
    VkWaylandSurfaceCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
        .display = display_get_display(display),
        .surface = widget_get_wl_surface(content)};
    return create && create(instance, &info, NULL, surface) == VK_SUCCESS;
}

struct wsi_interface wayland_wsi_interface(void) {
    return (struct wsi_interface){.required_extension_name =
                                      VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
                                  .init_display = init_display,
                                  .fini_display = fini_display,
                                  .init_window = init_window,
                                  .update_window = update_window,
                                  .fini_window = fini_window,
                                  .set_wsi_callbacks = set_callbacks,
                                  .create_surface = create_surface};
}
