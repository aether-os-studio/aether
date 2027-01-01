/* Weston renders into a separate surface around the client. EGL, Vulkan and
 * software buffers always cover exactly the SDL client area. */
static void release_frame_buffer(void *data, struct wl_buffer *buffer) {
    wl_buffer_destroy(buffer);
}
static const struct wl_buffer_listener frame_buffer_events = {
    release_frame_buffer};

static void draw_frame(SDL_WindowData *w) {
    if (!w->frame || !(frame_status(w->frame) & FRAME_STATUS_REPAINT))
        return;
    int width = frame_width(w->frame), height = frame_height(w->frame);
    if (width <= 0 || height <= 0 || width > INT_MAX / 4 / height)
        return;
    void *pixels;
    struct wl_buffer *buffer =
        sdl_wayland_buffer(w->waylandData->shm, width, height, width * 4,
                           WL_SHM_FORMAT_ARGB8888, &pixels);
    if (!buffer)
        return;
    cairo_surface_t *image = cairo_image_surface_create_for_data(
        pixels, CAIRO_FORMAT_ARGB32, width, height, width * 4);
    cairo_t *cr = cairo_create(image);
    frame_repaint(w->frame, cr);
    int x, y, cw, ch;
    frame_interior(w->frame, &x, &y, &cw, &ch);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_rectangle(cr, x, y, cw, ch);
    cairo_fill(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(image);
    wl_buffer_add_listener(buffer, &frame_buffer_events, NULL);
    wl_surface_attach(w->decoration, buffer, 0, 0);
    wl_surface_damage(w->decoration, 0, 0, width, height);
    wl_surface_commit(w->decoration);
    sdl_wayland_unmap(pixels, (size_t)width * 4 * height);
}

static void leave_frame(SDL_VideoData *v) {
    if (v->frame_focus) {
        SDL_WindowData *w = v->frame_focus->internal;
        v->frame_focus = NULL;
        frame_pointer_leave(w->frame, v->pointer);
        draw_frame(w);
    }
}

static void destroy_frame(SDL_Window *window) {
    SDL_WindowData *w = window->internal;
    if (w->waylandData->frame_focus == window)
        w->waylandData->frame_focus = NULL;
    if (w->subsurface)
        wl_subsurface_destroy(w->subsurface);
    if (w->decoration)
        wl_surface_destroy(w->decoration);
    if (w->frame)
        frame_destroy(w->frame);
    w->subsurface = NULL;
    w->decoration = NULL;
    w->frame = NULL;
}

static void update_frame(SDL_Window *window) {
    SDL_WindowData *w = window->internal;
    SDL_VideoData *v = w->waylandData;
    if (!v->subcompositor || w->fullscreen ||
        (window->flags & (SDL_WINDOW_BORDERLESS | SDL_WINDOW_POPUP_MENU |
                          SDL_WINDOW_TOOLTIP))) {
        destroy_frame(window);
        return;
    }
    if (!w->frame) {
        if (!v->frame_theme)
            v->frame_theme = theme_create();
        if (!v->frame_theme)
            return;
        unsigned buttons = FRAME_BUTTON_CLOSE | FRAME_BUTTON_MINIMIZE;
        if (window->flags & SDL_WINDOW_RESIZABLE)
            buttons |= FRAME_BUTTON_MAXIMIZE;
        w->frame = frame_create(v->frame_theme, window->w, window->h, buttons,
                                window->title ? window->title : "", NULL);
        w->decoration = wl_compositor_create_surface(v->compositor);
        if (!w->frame || !w->decoration ||
            !(w->subsurface = wl_subcompositor_get_subsurface(
                  v->subcompositor, w->decoration, w->surface))) {
            destroy_frame(window);
            return;
        }
        wl_surface_set_user_data(w->decoration, window);
        wl_subsurface_set_desync(w->subsurface);
    }
    (w->maximized ? frame_set_flag : frame_unset_flag)(w->frame,
                                                       FRAME_FLAG_MAXIMIZED);
    (w->active ? frame_set_flag : frame_unset_flag)(w->frame,
                                                    FRAME_FLAG_ACTIVE);
}

static void layout_frame(SDL_WindowData *w, int width, int height) {
    if (width <= 0 || height <= 0)
        return;
    if (!w->frame) {
        xdg_surface_set_window_geometry(w->shell, 0, 0, width, height);
        return;
    }
    int top, bottom, left, right;
    frame_decoration_sizes(w->frame, &top, &bottom, &left, &right);
    if (width > INT_MAX - left - right || height > INT_MAX - top - bottom)
        return;
    frame_resize_inside(w->frame, width, height);
    wl_subsurface_set_position(w->subsurface, -left, -top);
    int x, y, fw, fh;
    frame_input_rect(w->frame, &x, &y, &fw, &fh);
    xdg_surface_set_window_geometry(w->shell, x - left, y - top, fw, fh);
    struct wl_region *region =
        wl_compositor_create_region(w->waylandData->compositor);
    if (region) {
        wl_region_add(region, x, y, fw, fh);
        wl_region_subtract(region, left, top, width, height);
        wl_surface_set_input_region(w->decoration, region);
        wl_region_destroy(region);
    }
    draw_frame(w);
}

static void set_bordered(SDL_VideoDevice *device, SDL_Window *window,
                         bool bordered) {
    update_frame(window);
    layout_frame(window->internal, window->w, window->h);
    wl_surface_commit(window->internal->surface);
}

static void set_resizable(SDL_VideoDevice *device, SDL_Window *window,
                          bool resizable) {
    destroy_frame(window);
    set_bordered(device, window, !(window->flags & SDL_WINDOW_BORDERLESS));
}

static bool borders(SDL_VideoDevice *device, SDL_Window *window, int *top,
                    int *left, int *bottom, int *right) {
    *top = *bottom = *left = *right = 0;
    if (window->internal->frame)
        frame_border_sizes(window->internal->frame, top, bottom, left, right);
    return true;
}

static void frame_button(SDL_VideoData *v, Uint32 serial, Uint32 button,
                         Uint32 state) {
    SDL_Window *window = v->frame_focus;
    SDL_WindowData *w = window->internal;
    enum theme_location edge =
        frame_pointer_button(w->frame, v->pointer, button, state);
    Uint32 status = frame_status(w->frame);
    draw_frame(w);
    frame_status_clear(w->frame, FRAME_STATUS_ALL);
    if (status & FRAME_STATUS_MOVE)
        xdg_toplevel_move(w->toplevel, v->seat, serial);
    if ((status & FRAME_STATUS_RESIZE) &&
        (window->flags & SDL_WINDOW_RESIZABLE))
        xdg_toplevel_resize(w->toplevel, v->seat, serial, edge);
    if (status & FRAME_STATUS_MINIMIZE)
        xdg_toplevel_set_minimized(w->toplevel);
    if (status & FRAME_STATUS_MAXIMIZE) {
        if (w->maximized)
            xdg_toplevel_unset_maximized(w->toplevel);
        else
            xdg_toplevel_set_maximized(w->toplevel);
    }
    if (status & FRAME_STATUS_MENU)
        xdg_toplevel_show_window_menu(w->toplevel, v->seat, serial, v->frame_x,
                                      v->frame_y);
    if (status & FRAME_STATUS_CLOSE)
        SDL_SendWindowEvent(window, SDL_EVENT_WINDOW_CLOSE_REQUESTED, 0, 0);
}
