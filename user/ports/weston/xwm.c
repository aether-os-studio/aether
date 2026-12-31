#include "config.h"
#include "aether.h"
#include "xwayland/xwayland.h"
#include <libweston/plugin-registry.h>
#include <port-ipc.h>
#include <stdlib.h>
#include <unistd.h>

extern const struct weston_xwayland_surface_api surface_api;

struct xwm {
    struct weston_xserver server;
    int listener;
    struct wl_event_source *pending;
    struct wl_listener closed;
};

static void stop_listening(struct xwm *x) {
    if (x->pending)
        wl_event_source_remove(x->pending);
    x->pending = NULL;
    if (x->listener >= 0)
        close(x->listener);
    x->listener = -1;
}

static void destroyed(struct wl_listener *listener, void *data) {
    struct xwm *x = wl_container_of(listener, x, closed);
    wl_list_remove(&listener->link);
    stop_listening(x);
    if (x->server.wm)
        weston_wm_destroy(x->server.wm);
    weston_log_scope_destroy(x->server.wm_debug);
    free(x);
}

static int accept_wm(int listener, uint32_t mask, void *data) {
    struct xwm *x = data;
    int fd = port_accept(listener);
    if (fd < 0)
        return 0;
    if (port_peer(fd) != port_peer(wl_client_get_fd(x->server.client))) {
        close(fd);
        return 0;
    }
    stop_listening(x);
    x->server.wm = weston_wm_create(&x->server, fd);
    if (!x->server.wm) {
        weston_log("Cannot initialize the X window manager\n");
        wl_client_destroy(x->server.client);
    }
    return 0;
}

int aether_start_xwayland(struct weston_compositor *ec, bool rootful) {
    if (rootful || !ec->xwayland_interface)
        return aether_launch_client(
                   ec, (char *[]){"/bin/Xwayland", ":0", "-noreset", NULL})
                   ? 0
                   : -1;

    struct xwm *x = calloc(1, sizeof(*x));
    if (!x)
        return -1;
    char *service;
    if (asprintf(&service, "xwm/%d", getpid()) < 0) {
        free(x);
        return -1;
    }
    x->server.compositor = ec;
    x->server.wl_display = ec->wl_display;
    x->server.loop = wl_display_get_event_loop(ec->wl_display);
    x->listener = port_listen(service);
    if (x->listener < 0)
        goto fail;
    x->pending = wl_event_loop_add_fd(x->server.loop, x->listener,
                                      WL_EVENT_READABLE, accept_wm, x);
    if (!x->pending ||
        weston_plugin_api_register(ec, WESTON_XWAYLAND_SURFACE_API_NAME,
                                   &surface_api, sizeof(surface_api)) < 0)
        goto fail;
    x->server.client = aether_launch_client(
        ec, (char *[]){"/bin/Xwayland", ":0", "-noreset", "-rootless",
                       "-wm-service", service, NULL});
    if (!x->server.client)
        goto fail;
    x->server.wm_debug = weston_compositor_add_log_scope(
        ec, "xwm-wm-x11", "X window manager events\n", NULL, NULL, NULL);
    x->closed.notify = destroyed;
    wl_client_add_destroy_listener(x->server.client, &x->closed);
    free(service);
    return 0;
fail:
    stop_listening(x);
    free(service);
    free(x);
    return -1;
}
