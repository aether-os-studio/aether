/* A wayland client that draws as fast as the compositor will let it. */

#include <wayland-client.h>
#include <xdg-shell-client-protocol.h>

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* How long the client draws for, and how few frames would mean it never got
 * going. */
#define DRAW_MILLISECONDS 3000
#define LEAST_FRAMES 2

struct display_state {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    bool shm_has_xrgb8888;
};

struct buffer {
    struct wl_buffer *buffer;
    void *pixels;
    size_t size;
    int width;
    int height;
    int stride;
};

struct frame_state {
    struct display_state *display;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct buffer buffer;
    /* The size the compositor asked for. Zero until it has asked, which is
     * what makes the first configure the one that decides the buffer. */
    int width;
    int height;
    bool configured;
    bool running;
    uint32_t first; /* when the first callback arrived, in milliseconds */
    uint32_t last;  /* and the last, which is where the run ends */
    unsigned long frames;
};

/* Whether the compositor's shared memory can hold the one format this client
 * draws in. */
static void shm_format(void *data, struct wl_shm *shm, uint32_t format) {
    struct display_state *state = data;
    (void)shm;
    if (format == WL_SHM_FORMAT_XRGB8888)
        state->shm_has_xrgb8888 = true;
}

static const struct wl_shm_listener shm_listener = {
    .format = shm_format,
};

/* --- The registry --------------------------------------------------------- */

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface,
                            uint32_t version) {
    struct display_state *state = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        /* Version four is where damage_buffer arrived, and it is the last thing
         * this client wants from the compositor; asking for more than the
         * compositor has is a protocol error, so the smaller of the two is what
         * is bound. */
        uint32_t bind = version < 4 ? version : 4;
        state->compositor =
            wl_registry_bind(registry, name, &wl_compositor_interface, bind);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        state->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
        /* The listener goes on here rather than after the round trip that
         * brings the globals, because the formats are the compositor's answer
         * to the bind itself: they arrive in the very next flight of events,
         * and a listener added after it would be a client that asked and then
         * did not listen. */
        wl_shm_add_listener(state->shm, &shm_listener, state);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        state->wm_base =
            wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
    }
}

static void registry_global_remove(void *data, struct wl_registry *registry,
                                   uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

/* --- The window manager's side -------------------------------------------- */

/* A ping is the compositor asking whether the client is still there. */
static void wm_base_ping(void *data, struct xdg_wm_base *wm_base,
                         uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

/* --- The buffer ----------------------------------------------------------- */

/* A buffer the compositor can read, in memory both programs can see. */
static bool buffer_create(struct buffer *buffer, struct wl_shm *shm, int width,
                          int height) {
    int stride = width * 4;
    size_t size = (size_t)stride * (size_t)height;
    int fd = memfd_create("frames", 0);
    if (fd < 0) {
        fprintf(stderr, "frames: memfd_create: %s\n", strerror(errno));
        return false;
    }
    if (ftruncate(fd, (off_t)size) != 0) {
        fprintf(stderr, "frames: ftruncate: %s\n", strerror(errno));
        close(fd);
        return false;
    }
    void *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) {
        fprintf(stderr, "frames: mmap: %s\n", strerror(errno));
        close(fd);
        return false;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    /* The pool has the descriptor now; the mapping above is this program's own
     * and outlives the descriptor either way. */
    close(fd);
    if (pool == NULL) {
        fprintf(stderr, "frames: wl_shm_create_pool failed\n");
        return false;
    }
    struct wl_buffer *handle = wl_shm_pool_create_buffer(
        pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    if (handle == NULL) {
        fprintf(stderr, "frames: wl_shm_pool_create_buffer failed\n");
        return false;
    }
    *buffer = (struct buffer){.buffer = handle,
                              .pixels = pixels,
                              .size = size,
                              .width = width,
                              .height = height,
                              .stride = stride};
    return true;
}

/* --- Drawing -------------------------------------------------------------- */

/* Paints one frame into the buffer. */
static void draw(struct frame_state *state, unsigned long frame) {
    uint8_t red = (uint8_t)(frame * 5U);
    uint32_t base = 0xff000000U | ((uint32_t)red << 16) | 0x00003366U;
    uint32_t *row = state->buffer.pixels;
    int band = (int)(frame % (unsigned long)state->buffer.height);
    for (int y = 0; y < state->buffer.height; ++y) {
        /* The walking band is a lighter shade of the same colour, so the change
         * is visible and so that no two consecutive frames are equal even when
         * the frame counter wraps through the byte. */
        uint32_t colour = (y == band) ? (base | 0x00ccccccU) : base;
        for (int x = 0; x < state->buffer.width; ++x)
            row[x] = colour;
        row += state->buffer.width;
    }
}

/* --- The frame loop ------------------------------------------------------- */

static void frame_done(void *data, struct wl_callback *callback, uint32_t time);

/* One listener for the life of the program. */
static const struct wl_callback_listener frame_listener = {
    .done = frame_done,
};

/* The compositor is about to paint, and this is its answer to the callback the
 * *last* commit asked for. */
static void frame_done(void *data, struct wl_callback *callback,
                       uint32_t time) {
    struct frame_state *state = data;
    wl_callback_destroy(callback);

    state->frames++;
    if (state->first == 0)
        state->first = time;
    state->last = time;
    if (!state->running)
        return;
    if ((uint32_t)(time - state->first) >= DRAW_MILLISECONDS) {
        state->running = false;
        return;
    }
    draw(state, state->frames);
    wl_surface_attach(state->surface, state->buffer.buffer, 0, 0);
    wl_surface_damage(state->surface, 0, 0, state->buffer.width,
                      state->buffer.height);
    wl_callback_add_listener(wl_surface_frame(state->surface), &frame_listener,
                             state);
    wl_surface_commit(state->surface);
}

/* The compositor has decided how big the window is. */
static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface,
                                  uint32_t serial) {
    struct frame_state *state = data;
    xdg_surface_ack_configure(xdg_surface, serial);
    if (state->configured)
        return;
    if (state->width <= 0 || state->height <= 0) {
        /* A compositor may configure a window with no size of its own, which
         * means "whatever you like". */
        state->width = 1280;
        state->height = 800;
    }
    if (!buffer_create(&state->buffer, state->display->shm, state->width,
                       state->height))
        return;
    state->configured = true;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel,
                               int32_t width, int32_t height,
                               struct wl_array *states) {
    struct frame_state *state = data;
    (void)toplevel;
    (void)states;
    /* Only the first configure has a size this client acts on -- see
     * `xdg_surface_configure` -- but it is recorded every time so that a
     * compositor that resizes before the first commit is still obeyed. */
    if (!state->configured && width > 0 && height > 0) {
        state->width = width;
        state->height = height;
    }
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel) {
    struct frame_state *state = data;
    (void)toplevel;
    /* The compositor has asked the window to go away. There is nothing for
     * this client to save and nobody to ask, so it goes. */
    state->running = false;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
};

/* --- Keeping the connection alive ----------------------------------------- */

/* Reads and answers everything the compositor has to say, until it has said the
 * thing this call is waiting for or the connection ends. */
static int pump(struct display_state *display, bool (*done)(void *),
                void *data) {
    while (!done(data)) {
        if (wl_display_dispatch(display->display) < 0)
            return -1;
    }
    return 0;
}

static bool have_globals(void *data) {
    struct display_state *display = data;
    return display->compositor != NULL && display->shm != NULL &&
           display->wm_base != NULL;
}

static bool configured(void *data) {
    return ((struct frame_state *)data)->configured;
}

static bool finished(void *data) {
    return !((struct frame_state *)data)->running;
}

/* --- The program ---------------------------------------------------------- */

int main(void) {
    struct display_state display = {0};
    display.display = wl_display_connect(NULL);
    if (display.display == NULL) {
        fprintf(stderr, "frames: cannot reach the compositor: %s\n",
                strerror(errno));
        return 1;
    }

    struct wl_registry *registry = wl_display_get_registry(display.display);
    wl_registry_add_listener(registry, &registry_listener, &display);
    /* Two round trips: the first brings the globals, and the second brings
     * anything the objects bound during the first have to say -- which for
     * `wl_shm` is the list of formats, and the list is what the buffer below
     * depends on. */
    if (wl_display_roundtrip(display.display) < 0 ||
        wl_display_roundtrip(display.display) < 0) {
        fprintf(stderr, "frames: the compositor did not answer\n");
        return 1;
    }
    if (!have_globals(&display)) {
        fprintf(stderr, "frames: the compositor offers no %s\n",
                display.compositor == NULL ? "wl_compositor"
                : display.wm_base == NULL  ? "xdg_wm_base"
                                           : "wl_shm");
        return 1;
    }
    if (!display.shm_has_xrgb8888) {
        fprintf(stderr, "frames: the compositor cannot hold XRGB8888\n");
        return 1;
    }
    xdg_wm_base_add_listener(display.wm_base, &wm_base_listener, &display);

    struct frame_state state = {.display = &display, .running = true};
    state.surface = wl_compositor_create_surface(display.compositor);
    state.xdg_surface =
        xdg_wm_base_get_xdg_surface(display.wm_base, state.surface);
    xdg_surface_add_listener(state.xdg_surface, &xdg_surface_listener, &state);
    struct xdg_toplevel *toplevel = xdg_surface_get_toplevel(state.xdg_surface);
    xdg_toplevel_add_listener(toplevel, &toplevel_listener, &state);
    xdg_toplevel_set_title(toplevel, "frames");
    xdg_toplevel_set_app_id(toplevel, "aether.frames");

    /* The commit that asks to be configured. */
    wl_surface_commit(state.surface);
    /* Committing queues the request; the flush is what puts it on the wire. */
    (void)wl_display_flush(display.display);
    if (pump(&display, configured, &state) != 0) {
        fprintf(stderr, "frames: the compositor never configured the window\n");
        return 1;
    }

    /* The first frame, and the callback that starts the loop: every later
     * frame is drawn from `frame_done`. */
    draw(&state, 0);
    wl_surface_attach(state.surface, state.buffer.buffer, 0, 0);
    wl_surface_damage(state.surface, 0, 0, state.buffer.width,
                      state.buffer.height);
    wl_callback_add_listener(wl_surface_frame(state.surface), &frame_listener,
                             &state);
    wl_surface_commit(state.surface);
    (void)wl_display_flush(display.display);
    if (pump(&display, finished, &state) != 0) {
        fprintf(stderr, "frames: the connection ended after %lu frames\n",
                state.frames);
        return 1;
    }

    uint32_t elapsed = state.last - state.first;
    printf("frames: %lu frames drawn over %u ms\n", state.frames, elapsed);
    /* The rate is worked out in tenths, because there is no floating point in
     * this program and a whole number of frames a second loses the difference
     * between a compositor at fifty-nine and one at sixty. */
    if (elapsed != 0) {
        unsigned long tenths = (state.frames * 10000UL + elapsed / 2) / elapsed;
        printf("frames: %lu.%lu frames a second on a %dx%d window\n",
               tenths / 10, tenths % 10, state.buffer.width,
               state.buffer.height);
    }
    if (state.frames < LEAST_FRAMES) {
        fprintf(stderr, "frames: the compositor painted %lu frames in %u ms\n",
                state.frames, elapsed);
        return 1;
    }
    return 0;
}
