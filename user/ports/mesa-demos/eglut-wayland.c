#include <stdlib.h>
#include <time.h>
#include <wayland-egl.h>
#include <weston/window.h>
#include "eglutint.h"

struct view {
    struct window *window;
    struct widget *frame;
    struct widget *content;
    int configured;
};

/* EGLUT owns a single display. The toolkit handles input, decorations and
 * frame pacing. Mesa submits buffers on the content subsurface only. */
static struct display *display;

void _eglutNativeInitDisplay(void) {
    if (_eglut->display_name)
        setenv("WAYLAND_DISPLAY", _eglut->display_name, 1);
    display = display_create(NULL, NULL);
    if (!display)
        _eglutFatal("cannot connect to the Wayland display");
    _eglut->native_dpy = display_get_display(display);
    _eglut->surface_type = EGL_WINDOW_BIT;
}

void _eglutNativeFiniDisplay(void) {
    display_destroy(display);
    display = NULL;
    _eglut->native_dpy = NULL;
}

static void layout(struct widget *widget, int32_t width, int32_t height,
                   void *data) {
    struct view *view = data;
    struct rectangle area;
    widget_get_allocation(widget, &area);
    widget_set_allocation(view->content, area.x, area.y, width, height);
}

static void resize(struct widget *widget, int32_t width, int32_t height,
                   void *data) {
    struct eglut_window *win = data;
    if (width <= 0 || height <= 0 ||
        (width == win->native.width && height == win->native.height))
        return;
    win->native.width = width;
    win->native.height = height;
    wl_egl_window_resize(win->native.u.window, width, height, 0, 0);
    if (win->reshape_cb)
        win->reshape_cb(width, height);
    eglutPostRedisplay();
}

static void draw(struct widget *widget, void *data) {
    struct eglut_window *win = data;
    struct view *view = win->platform;
    view->configured = 1;
    _eglut->redisplay = 0;
    if (win->display_cb)
        win->display_cb();
    if (!eglSwapBuffers(_eglut->dpy, win->surface))
        _eglutFatal("eglSwapBuffers failed (0x%x)", eglGetError());
    if (_eglut->idle_cb)
        _eglut->idle_cb();
    if (_eglut->redisplay && !_eglut->unthrottled)
        widget_schedule_redraw(widget);
}

static void key(struct window *window, struct input *input, uint32_t time,
                uint32_t code, uint32_t sym, enum wl_keyboard_key_state state,
                void *data) {
    struct eglut_window *win = data;
    struct view *view = win->platform;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED)
        return;
    if (win->special_cb && sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12)
        win->special_cb(EGLUT_KEY_F1 + sym - XKB_KEY_F1);
    else if (win->special_cb && sym >= XKB_KEY_Left && sym <= XKB_KEY_Down)
        win->special_cb(EGLUT_KEY_LEFT + sym - XKB_KEY_Left);
    else if (win->keyboard_cb) {
        uint32_t ch = xkb_keysym_to_utf32(sym);
        if (ch && ch <= UINT8_MAX)
            win->keyboard_cb(ch);
    }
    if (_eglut->redisplay && !_eglut->unthrottled)
        widget_schedule_redraw(view->content);
}

static void close_view(void *data) { display_exit(display); }

void _eglutNativeInitWindow(struct eglut_window *win, const char *title, int x,
                            int y, int width, int height) {
    struct view *view = calloc(1, sizeof(*view));
    if (!view || !(view->window = window_create(display)))
        _eglutFatal("cannot create a Wayland window");
    win->platform = view;
    view->frame = window_frame_create(view->window, view);
    view->content =
        window_add_subsurface(view->window, win, SUBSURFACE_DESYNCHRONIZED);
    if (!view->frame || !view->content)
        _eglutFatal("cannot create the window frame or content surface");

    window_set_title(view->window, title);
    window_set_appid(view->window, title);
    window_set_user_data(view->window, win);
    window_set_close_handler(view->window, close_view);
    window_set_key_handler(view->window, key);
    widget_set_resize_handler(view->frame, layout);
    widget_set_use_cairo(view->content, 0);
    widget_set_resize_handler(view->content, resize);
    widget_set_redraw_handler(view->content, draw);
    widget_schedule_resize(view->frame, 1, 1);
    widget_schedule_resize(view->frame, width, height);

    win->native.width = width;
    win->native.height = height;
    win->native.u.window = wl_egl_window_create(
        widget_get_wl_surface(view->content), width, height);
    if (!win->native.u.window)
        _eglutFatal("cannot create the EGL native window");
}

void _eglutNativeFiniWindow(struct eglut_window *win) {
    struct view *view = win->platform;
    wl_egl_window_destroy(win->native.u.window);
    widget_destroy(view->content);
    widget_destroy(view->frame);
    window_destroy(view->window);
    free(view);
}

void _eglutNativeEventLoop(void) {
    /* The toolkit already waits for wl_surface.frame. A second wait in EGL
     * would stall the parent commit during a synchronized resize. */
    eglSwapInterval(_eglut->dpy, 0);
    if (!_eglut->unthrottled) {
        display_run(display);
        return;
    }

    struct eglut_window *win = _eglut->current;
    struct view *view = win->platform;
    const struct timespec immediate = {0};
    while (display_dispatch(display, view->configured && _eglut->redisplay
                                         ? &immediate
                                         : NULL) >= 0) {
        if (view->configured && _eglut->redisplay)
            draw(view->content, win);
    }
}
