#include <aether/syscall.h>
#include <stdio.h>
#include <port-ipc.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <xcb/randr.h>

static void check(bool ok, int line) {
    if (ok)
        return;
    char message[96];
    int n =
        snprintf(message, sizeof(message), "xwayland: failed at line %d", line);
    (void)aether_log_print(AETHER_LOG_ERROR, message, (size_t)n);
    _exit(1);
}

#define CHECK(x) check(!!(x), __LINE__)

int port_main(int argc, char **argv, char **envp) {
    (void)argc;
    (void)argv;
    (void)envp;
    int index;
    xcb_connection_t *c = xcb_connect(":0", &index);
    CHECK(!xcb_connection_has_error(c) && !index);
    xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    CHECK(s && s->root_depth == 24);
    xcb_randr_query_version_reply_t *version = xcb_randr_query_version_reply(
        c, xcb_randr_query_version(c, 1, 6), NULL);
    CHECK(version && version->major_version == 1);
    free(version);
    xcb_window_t w = xcb_generate_id(c);
    uint16_t width = s->width_in_pixels / 2, height = s->height_in_pixels / 2;
    uint32_t mask = XCB_EVENT_MASK_EXPOSURE;
    CHECK(!xcb_request_check(c, xcb_create_window_checked(
                                    c, s->root_depth, w, s->root, width / 2,
                                    height / 2, width, height, 0,
                                    XCB_WINDOW_CLASS_INPUT_OUTPUT,
                                    s->root_visual, XCB_CW_EVENT_MASK, &mask)));
    CHECK(!xcb_request_check(c, xcb_map_window_checked(c, w)));
    xcb_generic_event_t *event;
    do {
        event = xcb_wait_for_event(c);
        CHECK(event && event->response_type);
        bool exposed = (event->response_type & 0x7f) == XCB_EXPOSE;
        free(event);
        if (exposed)
            break;
    } while (true);
    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_gc(c, gc, w, 0, NULL);
    const uint32_t colors[] = {0x159c87, 0xe05236};
    for (unsigned i = 0; i < 2; ++i) {
        xcb_rectangle_t rect = {(int16_t)(i * (width / 2)), 0, width / 2,
                                height};
        xcb_change_gc(c, gc, XCB_GC_FOREGROUND, &colors[i]);
        xcb_poly_fill_rectangle(c, w, gc, 1, &rect);
    }
    xcb_get_image_reply_t *img =
        xcb_get_image_reply(c,
                            xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, w, 0,
                                          height / 2, width, 1, UINT32_MAX),
                            NULL);
    CHECK(img && xcb_get_image_data_length(img) >= 4 * width);
    const uint32_t *row = (const void *)xcb_get_image_data(img);
    for (unsigned i = 0; i < 2; ++i)
        CHECK((row[(2 * i + 1) * width / 4] & 0xffffffU) == colors[i]);
    free(img);
    /* Keep the window mapped for the independent scanout capture. */
    int ready = port_listen("tests/xcb-drawn");
    CHECK(ready >= 0);
    static const char message[] =
        "xwayland: native XCB window and readback passed";
    (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1);
    while ((event = xcb_wait_for_event(c)))
        free(event);
    close(ready);
    xcb_disconnect(c);
    return 0;
}
