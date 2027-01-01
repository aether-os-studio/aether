#include "SDL_internal.h"
#ifdef SDL_AETHER_WAYLAND
#include "video/SDL_sysvideo.h"
#include "video/SDL_egl_c.h"
#include "events/SDL_keyboard_c.h"
#include "events/SDL_events_c.h"
#include "events/SDL_mouse_c.h"
#include "events/SDL_windowevents_c.h"
#include "events/scancodes_linux.h"
#include "xdg-shell.h"
#include "relative-pointer-unstable-v1.h"
#include "pointer-constraints-unstable-v1.h"
#include <wayland-cursor.h>
#include <wayland-egl.h>
#include <limits.h>
#ifdef SDL_AETHER_WESTON
#include <weston/cairo-util.h>
#endif

extern int sdl_wayland_dispatch(struct wl_display *);
extern void sdl_wayland_close(int);
extern struct wl_buffer *sdl_wayland_buffer(struct wl_shm *, int, int, int,
                                            Uint32, void **);
extern void sdl_wayland_unmap(void *, size_t);

struct SDL_VideoData {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_output *output;
#ifdef SDL_AETHER_WESTON
    struct wl_subcompositor *subcompositor;
    struct theme *frame_theme;
    int frame_x, frame_y;
#endif
    SDL_Window *frame_focus;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct wl_cursor_theme *theme;
    struct wl_surface *cursor;
    Uint32 enter_serial;
    struct zwp_relative_pointer_manager_v1 *relative_manager;
    struct zwp_pointer_constraints_v1 *constraints;
    struct zwp_relative_pointer_v1 *relative;
    struct zwp_locked_pointer_v1 *lock;
    SDL_Window *locked_window;
    struct xdg_wm_base *wm;
    SDL_DisplayMode mode;
};

struct shm_buffer {
    struct shm_buffer *next;
    struct wl_buffer *buffer;
    void *data;
    size_t size;
    bool busy;
};

struct SDL_WindowData {
    SDL_VideoData *waylandData;
    struct wl_surface *surface;
    struct xdg_surface *shell;
    struct xdg_toplevel *toplevel;
    struct wl_egl_window *egl_window;
    EGLSurface egl_surface;
    struct shm_buffer *buffers;
    int width, height, pitch;
    void *pixels;
    bool configured, constrained, fullscreen, maximized, active, restore;
#ifdef SDL_AETHER_WESTON
    struct frame *frame;
    struct wl_surface *decoration;
    struct wl_subsurface *subsurface;
#endif
};

/* Use SDL's WSI against the same wl_display and wl_surface as input and EGL. */
#include "video/wayland/SDL_waylandvulkan.c"

#ifdef SDL_AETHER_WESTON
#include "wayland-frame.h"
#endif

static void show_cursor(SDL_VideoData *v) {
    if (!v->pointer || (!v->frame_focus && !SDL_GetMouseFocus()))
        return;
    if (!v->frame_focus && (v->lock || !SDL_CursorVisible())) {
        wl_pointer_set_cursor(v->pointer, v->enter_serial, NULL, 0, 0);
        return;
    }
    if (!v->theme)
        v->theme = wl_cursor_theme_load(NULL, 24, v->shm);
    if (!v->cursor)
        v->cursor = wl_compositor_create_surface(v->compositor);
    if (!v->theme || !v->cursor)
        return;
    struct wl_cursor *cursor = wl_cursor_theme_get_cursor(v->theme, "left_ptr");
    if (!cursor || !cursor->image_count)
        return;
    struct wl_cursor_image *image = cursor->images[0];
    struct wl_buffer *buffer = wl_cursor_image_get_buffer(image);
    if (!buffer)
        return;
    wl_pointer_set_cursor(v->pointer, v->enter_serial, v->cursor,
                          image->hotspot_x, image->hotspot_y);
    wl_surface_attach(v->cursor, buffer, 0, 0);
    wl_surface_damage(v->cursor, 0, 0, image->width, image->height);
    wl_surface_commit(v->cursor);
}

static void relative_motion(void *data, struct zwp_relative_pointer_v1 *pointer,
                            Uint32 hi, Uint32 lo, wl_fixed_t dx, wl_fixed_t dy,
                            wl_fixed_t raw_dx, wl_fixed_t raw_dy) {
    SDL_VideoData *v = data;
    if (v->locked_window)
        SDL_SendMouseMotion(0, v->locked_window, 0, true,
                            wl_fixed_to_double(raw_dx),
                            wl_fixed_to_double(raw_dy));
}

static const struct zwp_relative_pointer_v1_listener relative_events = {
    relative_motion};

static void unlock_mouse(SDL_VideoData *v) {
    if (v->lock)
        zwp_locked_pointer_v1_destroy(v->lock);
    if (v->relative)
        zwp_relative_pointer_v1_destroy(v->relative);
    v->lock = NULL;
    v->relative = NULL;
    v->locked_window = NULL;
}

static bool relative_mode(bool enabled) {
    SDL_VideoData *v = SDL_GetVideoDevice()->internal;
    unlock_mouse(v);
    if (enabled) {
        SDL_Window *window = SDL_GetKeyboardFocus();
        if (!window || !v->pointer || !v->relative_manager || !v->constraints)
            return SDL_SetError("Wayland relative input requires pointer lock "
                                "and keyboard focus");
        v->relative = zwp_relative_pointer_manager_v1_get_relative_pointer(
            v->relative_manager, v->pointer);
        v->lock = zwp_pointer_constraints_v1_lock_pointer(
            v->constraints, window->internal->surface, v->pointer, NULL,
            ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        if (!v->lock || !v->relative ||
            zwp_relative_pointer_v1_add_listener(v->relative, &relative_events,
                                                 v) < 0) {
            unlock_mouse(v);
            return SDL_SetError("Cannot lock Wayland pointer");
        }
        v->locked_window = window;
    }
    show_cursor(v);
    return true;
}

static void mouse_motion(void *data, struct wl_pointer *pointer, Uint32 time,
                         wl_fixed_t x, wl_fixed_t y) {
    SDL_Window *window = SDL_GetMouseFocus();
    SDL_VideoData *v = data;
#ifdef SDL_AETHER_WESTON
    if (v->frame_focus) {
        SDL_WindowData *w = v->frame_focus->internal;
        v->frame_x = wl_fixed_to_int(x);
        v->frame_y = wl_fixed_to_int(y);
        frame_pointer_motion(w->frame, pointer, v->frame_x, v->frame_y);
        draw_frame(w);
        return;
    }
#endif
    if (window && !v->lock)
        SDL_SendMouseMotion(0, window, 0, false, wl_fixed_to_double(x),
                            wl_fixed_to_double(y));
}

static void mouse_enter(void *data, struct wl_pointer *pointer, Uint32 serial,
                        struct wl_surface *surface, wl_fixed_t x,
                        wl_fixed_t y) {
    if (surface) {
        SDL_VideoData *v = data;
        v->enter_serial = serial;
        SDL_Window *window = wl_surface_get_user_data(surface);
#ifdef SDL_AETHER_WESTON
        if (window && surface == window->internal->decoration) {
            v->frame_focus = window;
            window = NULL;
        }
#endif
        SDL_SetMouseFocus(window);
        show_cursor(v);
        mouse_motion(data, pointer, 0, x, y);
    }
}

static void mouse_leave(void *data, struct wl_pointer *pointer, Uint32 serial,
                        struct wl_surface *surface) {
#ifdef SDL_AETHER_WESTON
    leave_frame(data);
#endif
    SDL_SetMouseFocus(NULL);
}

static void mouse_button(void *data, struct wl_pointer *pointer, Uint32 serial,
                         Uint32 time, Uint32 button, Uint32 state) {
#ifdef SDL_AETHER_WESTON
    SDL_VideoData *v = data;
    if (v->frame_focus) {
        frame_button(v, serial, button, state);
        return;
    }
#endif
    const Uint8 buttons[] = {SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT,
                             SDL_BUTTON_MIDDLE, SDL_BUTTON_X1, SDL_BUTTON_X2};
    Uint32 index = button - 0x110; /* evdev BTN_LEFT */
    SDL_Window *window = SDL_GetMouseFocus();
    if (window && index < SDL_arraysize(buttons))
        SDL_SendMouseButton(0, window, 0, buttons[index], state != 0);
}

static void mouse_axis(void *data, struct wl_pointer *pointer, Uint32 time,
                       Uint32 axis, wl_fixed_t amount) {
    SDL_Window *window = SDL_GetMouseFocus();
    float value = wl_fixed_to_double(amount) / 10.f;
    if (window)
        SDL_SendMouseWheel(0, window, 0, axis ? value : 0, axis ? 0 : -value,
                           SDL_MOUSEWHEEL_NORMAL);
}

static const struct wl_pointer_listener pointer_events = {
    mouse_enter, mouse_leave, mouse_motion, mouse_button, mouse_axis};

static void keymap(void *data, struct wl_keyboard *keyboard, Uint32 format,
                   int fd, Uint32 size) {
    sdl_wayland_close(fd);
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard,
                           Uint32 serial, struct wl_surface *surface,
                           struct wl_array *keys) {
    if (surface)
        SDL_SetKeyboardFocus(wl_surface_get_user_data(surface));
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard,
                           Uint32 serial, struct wl_surface *surface) {
    SDL_SetKeyboardFocus(NULL);
}

static void key(void *data, struct wl_keyboard *keyboard, Uint32 serial,
                Uint32 time, Uint32 code, Uint32 state) {
    if (code < SDL_arraysize(linux_scancode_table))
        SDL_SendKeyboardKey(0, 0, code, linux_scancode_table[code], state != 0);
}

static void modifiers(void *data, struct wl_keyboard *keyboard, Uint32 serial,
                      Uint32 depressed, Uint32 latched, Uint32 locked,
                      Uint32 group) {}

static const struct wl_keyboard_listener key_events = {
    keymap, keyboard_enter, keyboard_leave, key, modifiers};

static void capabilities(void *data, struct wl_seat *seat, Uint32 caps) {
    SDL_VideoData *v = data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !v->pointer) {
        v->pointer = wl_seat_get_pointer(seat);
        if (v->pointer)
            wl_pointer_add_listener(v->pointer, &pointer_events, v);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && v->pointer) {
        unlock_mouse(v);
#ifdef SDL_AETHER_WESTON
        leave_frame(v);
#endif
        wl_pointer_destroy(v->pointer);
        v->pointer = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !v->keyboard) {
        v->keyboard = wl_seat_get_keyboard(seat);
        if (v->keyboard)
            wl_keyboard_add_listener(v->keyboard, &key_events, v);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && v->keyboard) {
        wl_keyboard_destroy(v->keyboard);
        v->keyboard = NULL;
    }
}

static void ping(void *data, struct xdg_wm_base *wm, Uint32 serial) {
    xdg_wm_base_pong(wm, serial);
}

static void geometry(void *data, struct wl_output *output, int x, int y, int w,
                     int h, int subpixel, const char *make, const char *model,
                     int transform) {}

static void mode(void *data, struct wl_output *output, Uint32 flags, int width,
                 int height, int refresh) {
    SDL_VideoData *v = data;
    if (flags & WL_OUTPUT_MODE_CURRENT)
        v->mode = (SDL_DisplayMode){.format = SDL_PIXELFORMAT_XRGB8888,
                                    .w = width,
                                    .h = height,
                                    .refresh_rate = refresh / 1000.f};
}

static const struct wl_output_listener output_events = {geometry, mode};
static const struct wl_seat_listener seat_events = {capabilities};
static const struct xdg_wm_base_listener wm_events = {ping};

static void global(void *data, struct wl_registry *registry, Uint32 name,
                   const char *interface, Uint32 version) {
    SDL_VideoData *v = data;
    if (!v->compositor && !SDL_strcmp(interface, "wl_compositor"))
        v->compositor = wl_registry_bind(
            registry, name, &wl_compositor_interface, SDL_min(version, 4));
#ifdef SDL_AETHER_WESTON
    else if (!v->subcompositor && !SDL_strcmp(interface, "wl_subcompositor"))
        v->subcompositor =
            wl_registry_bind(registry, name, &wl_subcompositor_interface, 1);
#endif
    else if (!v->shm && !SDL_strcmp(interface, "wl_shm"))
        v->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    else if (!v->relative_manager &&
             !SDL_strcmp(interface,
                         zwp_relative_pointer_manager_v1_interface.name))
        v->relative_manager = wl_registry_bind(
            registry, name, &zwp_relative_pointer_manager_v1_interface, 1);
    else if (!v->constraints &&
             !SDL_strcmp(interface, zwp_pointer_constraints_v1_interface.name))
        v->constraints = wl_registry_bind(
            registry, name, &zwp_pointer_constraints_v1_interface, 1);
    else if (!v->wm && !SDL_strcmp(interface, "xdg_wm_base")) {
        v->wm = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
        if (v->wm)
            xdg_wm_base_add_listener(v->wm, &wm_events, v);
    } else if (!v->seat && !SDL_strcmp(interface, "wl_seat")) {
        v->seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
        if (v->seat)
            wl_seat_add_listener(v->seat, &seat_events, v);
    } else if (!v->output && !SDL_strcmp(interface, "wl_output")) {
        v->output = wl_registry_bind(registry, name, &wl_output_interface, 1);
        if (v->output)
            wl_output_add_listener(v->output, &output_events, v);
    }
}

static void removed(void *data, struct wl_registry *registry, Uint32 name) {}
static const struct wl_registry_listener registry_events = {global, removed};

static bool init_video(SDL_VideoDevice *device) {
    SDL_VideoData *v = device->internal;
    v->display = wl_display_connect(SDL_getenv("WAYLAND_DISPLAY"));
    if (!v->display || !(v->registry = wl_display_get_registry(v->display)) ||
        wl_registry_add_listener(v->registry, &registry_events, v) < 0 ||
        wl_display_roundtrip(v->display) < 0 ||
        wl_display_roundtrip(v->display) < 0)
        return SDL_SetError("Cannot connect to Wayland display");
    if (!v->compositor || !v->shm || !v->wm || v->mode.w <= 0 || v->mode.h <= 0)
        return SDL_SetError("Wayland requires wl_compositor, wl_shm, "
                            "xdg_wm_base and an output");
    SDL_GetMouse()->SetRelativeMouseMode = relative_mode;
    return SDL_AddBasicVideoDisplay(&v->mode) != 0;
}

static void quit_video(SDL_VideoDevice *device) {
    SDL_VideoData *v = device->internal;
    SDL_GetMouse()->SetRelativeMouseMode = NULL;
    unlock_mouse(v);
    if (v->relative_manager)
        zwp_relative_pointer_manager_v1_destroy(v->relative_manager);
    if (v->constraints)
        zwp_pointer_constraints_v1_destroy(v->constraints);
    if (v->cursor)
        wl_surface_destroy(v->cursor);
    if (v->theme)
        wl_cursor_theme_destroy(v->theme);
    if (v->pointer)
        wl_pointer_destroy(v->pointer);
    if (v->keyboard)
        wl_keyboard_destroy(v->keyboard);
    if (v->seat)
        wl_seat_destroy(v->seat);
    if (v->output)
        wl_output_destroy(v->output);
    if (v->wm)
        xdg_wm_base_destroy(v->wm);
    if (v->shm)
        wl_shm_destroy(v->shm);
#ifdef SDL_AETHER_WESTON
    if (v->frame_theme)
        theme_destroy(v->frame_theme);
    if (v->subcompositor)
        wl_subcompositor_destroy(v->subcompositor);
#endif
    if (v->compositor)
        wl_compositor_destroy(v->compositor);
    if (v->registry)
        wl_registry_destroy(v->registry);
    if (v->display)
        wl_display_disconnect(v->display);
    SDL_zerop(v);
}

static void pump(SDL_VideoDevice *device) {
    if (sdl_wayland_dispatch(device->internal->display) < 0)
        SDL_SendQuit();
}

static void layout_window(SDL_Window *window, int width, int height) {
    SDL_WindowData *w = window->internal;
    /* The framebuffer alpha channel belongs to the application. Only
     * transparent windows opt in to compositing it with the desktop. */
    struct wl_region *opaque = NULL;
    if (!(window->flags & SDL_WINDOW_TRANSPARENT)) {
        opaque = wl_compositor_create_region(w->waylandData->compositor);
        if (opaque)
            wl_region_add(opaque, 0, 0, width, height);
    }
    wl_surface_set_opaque_region(w->surface, opaque);
    if (opaque)
        wl_region_destroy(opaque);
#ifdef SDL_AETHER_WESTON
    layout_frame(w, width, height);
#endif
}

static void configure(void *data, struct xdg_surface *surface, Uint32 serial) {
    SDL_Window *window = data;
    SDL_WindowData *w = window->internal;
    xdg_surface_ack_configure(surface, serial);
    w->configured = true;
    if (w->maximized && !w->fullscreen)
        SDL_SendWindowEvent(window, SDL_EVENT_WINDOW_MAXIMIZED, 0, 0);
    else if (!w->fullscreen && (window->flags & SDL_WINDOW_MAXIMIZED))
        SDL_SendWindowEvent(window, SDL_EVENT_WINDOW_RESTORED, 0, 0);
#ifdef SDL_AETHER_WESTON
    update_frame(window);
    if (w->frame && w->width > 0 && w->height > 0) {
        int top, bottom, left, right;
        frame_border_sizes(w->frame, &top, &bottom, &left, &right);
        w->width = SDL_max(1, w->width - left - right);
        w->height = SDL_max(1, w->height - top - bottom);
    }
#endif
    if (w->restore) {
        w->width = window->floating.w;
        w->height = window->floating.h;
        w->restore = false;
    }
    layout_window(window, w->width > 0 ? w->width : window->w,
                  w->height > 0 ? w->height : window->h);
    if (w->width > 0 && w->height > 0) {
        if (w->egl_window)
            wl_egl_window_resize(w->egl_window, w->width, w->height, 0, 0);
        SDL_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, w->width,
                            w->height);
    }
}

static void resize(void *data, struct xdg_toplevel *toplevel, int width,
                   int height, struct wl_array *states) {
    SDL_WindowData *w = ((SDL_Window *)data)->internal;
    bool constrained = w->constrained;
    w->fullscreen = w->maximized = w->active = false;
    Uint32 *state;
    wl_array_for_each(state, states) {
        w->fullscreen |= *state == XDG_TOPLEVEL_STATE_FULLSCREEN;
        w->maximized |= *state == XDG_TOPLEVEL_STATE_MAXIMIZED;
        w->active |= *state == XDG_TOPLEVEL_STATE_ACTIVATED;
    }
    w->constrained = w->fullscreen || w->maximized;
    w->restore = constrained && !w->constrained && (!width || !height);
    w->width = width;
    w->height = height;
}

static void close_window(void *data, struct xdg_toplevel *toplevel) {
    SDL_SendWindowEvent(data, SDL_EVENT_WINDOW_CLOSE_REQUESTED, 0, 0);
}
static const struct xdg_surface_listener shell_events = {configure};
static const struct xdg_toplevel_listener window_events = {resize,
                                                           close_window};

static void title(SDL_VideoDevice *device, SDL_Window *window) {
    xdg_toplevel_set_title(window->internal->toplevel,
                           window->title ? window->title : "");
#ifdef SDL_AETHER_WESTON
    if (window->internal->frame) {
        frame_set_title(window->internal->frame,
                        window->title ? window->title : "");
        draw_frame(window->internal);
    }
#endif
}

static bool create_window(SDL_VideoDevice *device, SDL_Window *window,
                          SDL_PropertiesID props) {
    SDL_VideoData *v = device->internal;
    SDL_WindowData *w = SDL_calloc(1, sizeof(*w));
    if (!w)
        return false;
    window->internal = w;
    w->waylandData = v;
    w->surface = wl_compositor_create_surface(v->compositor);
    if (!w->surface ||
        !(w->shell = xdg_wm_base_get_xdg_surface(v->wm, w->surface)) ||
        !(w->toplevel = xdg_surface_get_toplevel(w->shell)))
        return SDL_SetError("Cannot create Wayland surface");
    wl_surface_set_user_data(w->surface, window);
    xdg_surface_add_listener(w->shell, &shell_events, window);
    xdg_toplevel_add_listener(w->toplevel, &window_events, window);
    title(device, window);
    wl_surface_commit(w->surface);
    while (!w->configured)
        if (wl_display_dispatch(v->display) < 0)
            return SDL_SetError("Wayland configuration failed");
    if (window->flags & SDL_WINDOW_OPENGL) {
        if ((window->flags & SDL_WINDOW_TRANSPARENT) &&
            !device->gl_config.alpha_size)
            device->gl_config.alpha_size = 8;
        w->egl_window = wl_egl_window_create(w->surface, window->w, window->h);
        if (!w->egl_window || !(w->egl_surface = SDL_EGL_CreateSurface(
                                    device, window, w->egl_window)))
            return false;
    }
    SDL_PropertiesID properties = SDL_GetWindowProperties(window);
    SDL_SetPointerProperty(properties, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER,
                           v->display);
    SDL_SetPointerProperty(properties, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER,
                           w->surface);
    return true;
}

static void set_size(SDL_VideoDevice *device, SDL_Window *window) {
    SDL_WindowData *w = window->internal;
    int width = window->pending.w, height = window->pending.h;
    if (w->constrained && w->width > 0 && w->height > 0) {
        width = w->width;
        height = w->height;
    }
    layout_window(window, width, height);
    if (w->egl_window)
        wl_egl_window_resize(w->egl_window, width, height, 0, 0);
    SDL_SendWindowEvent(window, SDL_EVENT_WINDOW_RESIZED, width, height);
}

static SDL_FullscreenResult fullscreen(SDL_VideoDevice *device,
                                       SDL_Window *window,
                                       SDL_VideoDisplay *display,
                                       SDL_FullscreenOp op) {
    SDL_VideoData *v = device->internal;
    if (op == SDL_FULLSCREEN_OP_LEAVE)
        xdg_toplevel_unset_fullscreen(window->internal->toplevel);
    else
        xdg_toplevel_set_fullscreen(window->internal->toplevel, v->output);
    return wl_display_roundtrip(v->display) < 0 ? SDL_FULLSCREEN_FAILED
                                                : SDL_FULLSCREEN_SUCCEEDED;
}

static void destroy_framebuffer(SDL_VideoDevice *device, SDL_Window *window) {
    SDL_WindowData *w = window->internal;
    if (!w)
        return;
    while (w->buffers) {
        struct shm_buffer *b = w->buffers;
        w->buffers = b->next;
        wl_buffer_destroy(b->buffer);
        sdl_wayland_unmap(b->data, b->size);
        SDL_free(b);
    }
    SDL_free(w->pixels);
    w->pixels = NULL;
}

static void destroy_window(SDL_VideoDevice *device, SDL_Window *window) {
    SDL_WindowData *w = window->internal;
    if (!w)
        return;
    if (device->internal->locked_window == window)
        unlock_mouse(device->internal);
    destroy_framebuffer(device, window);
#ifdef SDL_AETHER_WESTON
    destroy_frame(window);
#endif
    if (w->egl_surface)
        SDL_EGL_DestroySurface(device, w->egl_surface);
    if (w->egl_window)
        wl_egl_window_destroy(w->egl_window);
    if (w->toplevel)
        xdg_toplevel_destroy(w->toplevel);
    if (w->shell)
        xdg_surface_destroy(w->shell);
    if (w->surface)
        wl_surface_destroy(w->surface);
    SDL_free(w);
    window->internal = NULL;
}

static void release(void *data, struct wl_buffer *buffer) {
    ((struct shm_buffer *)data)->busy = false;
}
static const struct wl_buffer_listener buffer_events = {release};
static bool create_framebuffer(SDL_VideoDevice *device, SDL_Window *window,
                               SDL_PixelFormat *format, void **pixels,
                               int *pitch) {
    SDL_WindowData *w = window->internal;
    int width, height;
    if (!SDL_GetWindowSizeInPixels(window, &width, &height))
        return false;
    if (width <= 0 || height <= 0 || width > INT_MAX / 4 / height)
        return SDL_SetError("Invalid wl_shm_pool dimensions");
    destroy_framebuffer(device, window);
    *pitch = w->pitch = width * 4;
    *format = (window->flags & SDL_WINDOW_TRANSPARENT)
                  ? SDL_PIXELFORMAT_ARGB8888
                  : SDL_PIXELFORMAT_XRGB8888;
    *pixels = w->pixels = SDL_calloc(height, w->pitch);
    return *pixels != NULL;
}

static bool update_framebuffer(SDL_VideoDevice *device, SDL_Window *window,
                               const SDL_Rect *rects, int count) {
    SDL_VideoData *v = device->internal;
    SDL_WindowData *w = window->internal;
    if (!window->surface || !w->pixels)
        return SDL_SetError("Missing Wayland window surface");
    int width = window->surface->w, height = window->surface->h;
    size_t size = (size_t)w->pitch * height;
    struct shm_buffer *b = w->buffers;
    while (b && b->busy)
        b = b->next;
    if (!b) {
        b = SDL_calloc(1, sizeof(*b));
        if (!b)
            return false;
        b->buffer = sdl_wayland_buffer(v->shm, width, height, w->pitch,
                                       (window->flags & SDL_WINDOW_TRANSPARENT)
                                           ? WL_SHM_FORMAT_ARGB8888
                                           : WL_SHM_FORMAT_XRGB8888,
                                       &b->data);
        if (!b->buffer) {
            SDL_free(b);
            return SDL_SetError("Cannot allocate Wayland buffer");
        }
        b->size = size;
        wl_buffer_add_listener(b->buffer, &buffer_events, b);
        b->next = w->buffers;
        w->buffers = b;
    }
    SDL_memcpy(b->data, w->pixels, size);
    b->busy = true;
    wl_surface_attach(w->surface, b->buffer, 0, 0);
    wl_surface_damage(w->surface, 0, 0, width, height);
    wl_surface_commit(w->surface);
    return wl_display_roundtrip(v->display) >= 0;
}

static bool load_gl(SDL_VideoDevice *device, const char *path) {
    return SDL_EGL_LoadLibrary(device, path, device->internal->display,
                               EGL_PLATFORM_WAYLAND_KHR);
}
static SDL_GLContext context(SDL_VideoDevice *device, SDL_Window *window) {
    return SDL_EGL_CreateContext(device, window->internal->egl_surface);
}
static SDL_EGLSurface egl_surface(SDL_VideoDevice *device, SDL_Window *window) {
    return window ? window->internal->egl_surface : EGL_NO_SURFACE;
}
static bool make_current(SDL_VideoDevice *device, SDL_Window *window,
                         SDL_GLContext ctx) {
    return SDL_EGL_MakeCurrent(device, egl_surface(device, window), ctx);
}
static bool swap(SDL_VideoDevice *device, SDL_Window *window) {
    return SDL_EGL_SwapBuffers(device, window->internal->egl_surface);
}
static void free_video(SDL_VideoDevice *device) {
    SDL_free(device->internal);
    SDL_free(device);
}

static SDL_VideoDevice *create_video(void) {
    if (!SDL_getenv("WAYLAND_DISPLAY") && !SDL_GetHint(SDL_HINT_VIDEO_DRIVER))
        return NULL;
    SDL_VideoDevice *device = SDL_calloc(1, sizeof(*device));
    if (!device)
        return NULL;
    device->internal = SDL_calloc(1, sizeof(SDL_VideoData));
    if (!device->internal) {
        SDL_free(device);
        return NULL;
    }
    device->VideoInit = init_video;
    device->VideoQuit = quit_video;
    device->PumpEvents = pump;
    device->CreateSDLWindow = create_window;
    device->DestroyWindow = destroy_window;
    device->SetWindowTitle = title;
    device->SetWindowSize = set_size;
#ifdef SDL_AETHER_WESTON
    device->SetWindowBordered = set_bordered;
    device->SetWindowResizable = set_resizable;
    device->GetWindowBordersSize = borders;
#endif
    device->SetWindowFullscreen = fullscreen;
    device->CreateWindowFramebuffer = create_framebuffer;
    device->UpdateWindowFramebuffer = update_framebuffer;
    device->DestroyWindowFramebuffer = destroy_framebuffer;
    device->Vulkan_LoadLibrary = Wayland_Vulkan_LoadLibrary;
    device->Vulkan_UnloadLibrary = Wayland_Vulkan_UnloadLibrary;
    device->Vulkan_GetInstanceExtensions = Wayland_Vulkan_GetInstanceExtensions;
    device->Vulkan_CreateSurface = Wayland_Vulkan_CreateSurface;
    device->Vulkan_DestroySurface = Wayland_Vulkan_DestroySurface;
    device->Vulkan_GetPresentationSupport =
        Wayland_Vulkan_GetPresentationSupport;
    device->GL_LoadLibrary = load_gl;
    device->GL_UnloadLibrary = SDL_EGL_UnloadLibrary;
    device->GL_GetProcAddress = SDL_EGL_GetProcAddressInternal;
    device->GL_CreateContext = context;
    device->GL_DestroyContext = SDL_EGL_DestroyContext;
    device->GL_GetEGLSurface = egl_surface;
    device->GL_MakeCurrent = make_current;
    device->GL_SetSwapInterval = SDL_EGL_SetSwapInterval;
    device->GL_GetSwapInterval = SDL_EGL_GetSwapInterval;
    device->GL_SwapWindow = swap;
    device->free = free_video;
    return device;
}

VideoBootStrap AetherWayland_bootstrap = {"wayland", "Wayland (Aether IPC)",
                                          create_video, NULL, false};
#endif
