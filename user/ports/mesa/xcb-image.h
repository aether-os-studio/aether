#pragma once

#include "dri_util.h"
#include "util/format/u_formats.h"
#include <stdlib.h>
#include <unistd.h>
#include <xcb/aether.h>
#include <xcb/xcbext.h>

/* A present reply releases the previous image and supplies the next drawable
 * size. If the reply is late we can draw into a spare while it is in flight. */
struct xcb_image_slot {
    struct dri_image *image;
    uint32_t id;
    int width, height;
};

struct xcb_presenter {
    xcb_connection_t *connection;
    xcb_window_t window;
    struct dri_screen *screen;
    enum pipe_format format;
    struct xcb_image_slot front, back, retiring;
    xcb_aether_present_cookie_t pending;
    int x, y, width, height;
};

static void xcb_image_drop(struct xcb_presenter *p,
                           struct xcb_image_slot *slot) {
    if (slot->image) {
        xcb_aether_release(p->connection, slot->id);
        dri2_destroy_image(slot->image);
        *slot = (struct xcb_image_slot){0};
    }
}

static void xcb_presenter_destroy(struct xcb_presenter *p) {
    if (!p)
        return;
    if (p->pending.sequence)
        xcb_discard_reply(p->connection, p->pending.sequence);
    xcb_image_drop(p, &p->front);
    xcb_image_drop(p, &p->retiring);
    xcb_image_drop(p, &p->back);
    free(p);
}

static struct xcb_presenter *xcb_presenter_create(xcb_connection_t *connection,
                                                  xcb_window_t window,
                                                  struct dri_screen *screen,
                                                  int depth, int width,
                                                  int height) {
    if (depth != 24 && depth != 32)
        return NULL;
    const xcb_query_extension_reply_t *ext =
        xcb_get_extension_data(connection, &xcb_aether_id);
    if (!ext || !ext->present)
        return NULL;
    struct xcb_presenter *p = calloc(1, sizeof(*p));
    if (p) {
        p->connection = connection;
        p->window = window;
        p->screen = screen;
        p->format = depth == 32 ? PIPE_FORMAT_B8G8R8A8_UNORM
                                : PIPE_FORMAT_B8G8R8X8_UNORM;
        p->width = width;
        p->height = height;
    }
    return p;
}

static bool xcb_image_create(struct xcb_presenter *p) {
    int fd;
    struct dri_image *image = dri_create_present_image(
        p->screen, p->width, p->height, p->format, &fd);
    if (!image)
        return false;
    uint32_t id = xcb_generate_id(p->connection);
    xcb_void_cookie_t cookie = xcb_aether_import_checked(p->connection, id, fd);
    xcb_generic_error_t *error = xcb_request_check(p->connection, cookie);
    if (error || xcb_connection_has_error(p->connection)) {
        free(error);
        dri2_destroy_image(image);
        return false;
    }
    p->back = (struct xcb_image_slot){image, id, p->width, p->height};
    return true;
}

static bool xcb_presenter_update(struct xcb_presenter *p, bool wait) {
    if (!p->pending.sequence)
        return true;
    void *data;
    if (wait) {
        data = xcb_aether_present_reply(p->connection, p->pending, NULL);
    } else if (!xcb_poll_for_reply(p->connection, p->pending.sequence, &data,
                                   NULL)) {
        return !xcb_connection_has_error(p->connection);
    }
    p->pending.sequence = 0;
    xcb_aether_present_reply_t *reply = data;
    if (!reply)
        return false;
    p->x = reply->x;
    p->y = reply->y;
    p->width = reply->width;
    p->height = reply->height;
    free(reply);
    return true;
}

static bool xcb_presenter_geometry(struct xcb_presenter **presenter, int *x,
                                   int *y, int *width, int *height) {
    struct xcb_presenter *p = *presenter;
    if (!p || !p->pending.sequence)
        return false;
    if (!xcb_presenter_update(p, false)) {
        xcb_presenter_destroy(p);
        *presenter = NULL;
        return false;
    }
    *x = p->x;
    *y = p->y;
    *width = p->width;
    *height = p->height;
    return true;
}

static bool xcb_presenter_begin(struct xcb_presenter *p) {
    if (!p->back.image && p->retiring.image && !p->pending.sequence) {
        p->back = p->retiring;
        p->retiring = (struct xcb_image_slot){0};
    }
    if (p->back.width != p->width || p->back.height != p->height)
        xcb_image_drop(p, &p->back);
    return p->back.image || xcb_image_create(p);
}

static void xcb_presenter_swap(struct xcb_presenter **presenter,
                               struct dri_drawable *draw, int count,
                               const int *rects) {
    struct xcb_presenter *p = *presenter;
    if (p && !xcb_presenter_begin(p)) {
        xcb_presenter_destroy(p);
        *presenter = p = NULL;
    }
    driSwapBuffers(draw, count, rects, p ? p->back.image : NULL);
    if (!p)
        return;
    /* Wait only after queuing this frame's draws, before recycling the
     * previously submitted image. */
    if (!xcb_presenter_update(p, true)) {
        xcb_presenter_destroy(p);
        *presenter = NULL;
        return;
    }
    p->pending =
        xcb_aether_present(p->connection, p->back.id, p->window, p->front.id);
    xcb_flush(p->connection);
    struct xcb_image_slot spare = p->retiring;
    p->retiring = p->front;
    p->front = p->back;
    p->back = spare;
}
