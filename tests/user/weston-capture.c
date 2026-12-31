#include <aether/display.h>
#include <stdbool.h>
#include <aether/syscall.h>
#include <limits.h>
#include <port-ipc.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "weston-capture.h"

struct capture {
    struct wl_output *output;
    struct wl_shm *shm;
    struct weston_capture_v1 *manager;
    int width, height, result;
    uint32_t format;
};

static void global(void *data, struct wl_registry *registry, uint32_t id,
                   const char *name, uint32_t version) {
    (void)version;
    struct capture *c = data;
    if (!strcmp(name, "wl_output") && !c->output)
        c->output = wl_registry_bind(registry, id, &wl_output_interface, 1);
    if (!strcmp(name, "wl_shm"))
        c->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    if (!strcmp(name, "weston_capture_v1"))
        c->manager =
            wl_registry_bind(registry, id, &weston_capture_v1_interface, 1);
}

static void removed(void *data, struct wl_registry *registry, uint32_t id) {
    (void)data;
    (void)registry;
    (void)id;
}

static void size_changed(void *data, struct weston_capture_source_v1 *source,
                         int width, int height) {
    (void)source;
    struct capture *c = data;
    c->width = width;
    c->height = height;
}

static void format_changed(void *data, struct weston_capture_source_v1 *source,
                           uint32_t format) {
    (void)source;
    ((struct capture *)data)->format = format;
}

static void complete(void *data, struct weston_capture_source_v1 *source) {
    (void)source;
    ((struct capture *)data)->result = 1;
}

static void failed(void *data, struct weston_capture_source_v1 *source,
                   const char *reason) {
    (void)source;
    if (reason)
        (void)aether_log_print(AETHER_LOG_ERROR, reason, strlen(reason));
    ((struct capture *)data)->result = -1;
}

static void retry(void *data, struct weston_capture_source_v1 *source) {
    failed(data, source, "weston: capture changed size");
}

static const struct weston_capture_source_v1_listener listener = {
    .size = size_changed,
    .format = format_changed,
    .complete = complete,
    .failed = failed,
    .retry = retry};
static const struct wl_registry_listener globals = {global, removed};

static bool pattern(struct capture *c, const uint32_t *image) {
    const uint32_t expected[] = {0xff0000, 0x00ff00, 0x0000ff, 0x7f7f7f};
    for (int y = 0; y < c->height; ++y) {
        int band = y / (c->height / 4);
        if (band >= 4)
            band = 3;
        for (int x = 0; x < c->width; ++x)
            if ((image[y * c->width + x] & 0xffffff) != expected[band])
                return false;
    }
    return true;
}

static bool x11_window(struct capture *c, const uint32_t *image) {
    int rows = 0;
    for (int y = 0; y < c->height; ++y) {
        int left = 0, right = 0;
        for (int x = 0; x < c->width; ++x) {
            uint32_t color = image[y * c->width + x] & 0xffffff;
            if (color == 0x159c87)
                ++left;
            if (left && color == 0xe05236)
                ++right;
        }
        if (left > c->width / 16 && right > c->width / 16)
            ++rows;
    }
    return rows > c->height / 8;
}

int port_main(int argc, char **argv, char **envp) {
    bool x11 = argc > 1 && !strcmp(argv[1], "--x11");
    (void)envp;
    struct wl_display *display = wl_display_connect(NULL);
    if (!display)
        return 1;
    struct capture c = {0};
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &globals, &c);
    if (wl_display_roundtrip(display) < 0 || !c.output || !c.shm || !c.manager)
        return 2;
    struct weston_capture_source_v1 *source = weston_capture_v1_create(
        c.manager, c.output, WESTON_CAPTURE_V1_SOURCE_FRAMEBUFFER);
    weston_capture_source_v1_add_listener(source, &listener, &c);
    if (wl_display_roundtrip(display) < 0 || c.width <= 0 || c.height < 4 ||
        c.width > INT_MAX / c.height / 4 ||
        (c.format != AETHER_DISPLAY_FORMAT_XRGB8888 &&
         c.format != AETHER_DISPLAY_FORMAT_ARGB8888))
        return 3;
    int bytes = c.width * c.height * 4;
    int fd = port_memory_create((size_t)bytes);
    if (fd < 0)
        return 4;
    uint32_t *image = mmap(NULL, (size_t)bytes, PROT_READ, MAP_SHARED, fd, 0);
    if (image == MAP_FAILED)
        return 5;
    struct wl_shm_pool *pool = wl_shm_create_pool(c.shm, fd, bytes);
    uint32_t format = c.format == AETHER_DISPLAY_FORMAT_ARGB8888
                          ? WL_SHM_FORMAT_ARGB8888
                          : WL_SHM_FORMAT_XRGB8888;
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(
        pool, 0, c.width, c.height, c.width * 4, format);
    wl_shm_pool_destroy(pool);
    close(fd);
    do {
        c.result = 0;
        weston_capture_source_v1_capture(source, buffer);
        while (!c.result && wl_display_dispatch(display) >= 0)
            ;
        if (c.result <= 0)
            return 6;
    } while (!(x11 ? x11_window(&c, image) : pattern(&c, image)));
    munmap(image, (size_t)bytes);
    wl_buffer_destroy(buffer);
    weston_capture_source_v1_destroy(source);
    weston_capture_v1_destroy(c.manager);
    wl_output_destroy(c.output);
    wl_shm_destroy(c.shm);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    const char *message =
        x11 ? "weston: captured rootless X11 window"
            : "weston: captured four SHM color bands from the framebuffer";
    (void)aether_log_print(AETHER_LOG_INFO, message, strlen(message));
    return 0;
}
