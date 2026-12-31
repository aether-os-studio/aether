#include "config.h"
#include "aether.h"
#include "frontend/weston.h"
#include <aether/syscall.h>
#include <poll.h>
#include <port-ipc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct helper {
    struct wl_listener closed;
    aether_handle_t thread;
};

static void helper_closed(struct wl_listener *listener, void *data) {
    struct helper *child = wl_container_of(listener, child, closed);
    wl_list_remove(&listener->link);
    aether_destroy_handle(child->thread);
    free(child);
}

char *wet_get_libexec_path(const char *name) {
    char *path;
    return asprintf(&path, "%s/%s", LIBEXECDIR, name) < 0 ? NULL : path;
}

/* The shell binds privileged protocols only for its own client. Use an
 * unpublished-to-Wayland, short-lived rendezvous and verify the sender's
 * kernel program ID before handing the connection to libwayland. */
struct wl_client *aether_launch_client(struct weston_compositor *ec,
                                       char *const *argv) {
    static uint64_t serial;
    char *service = NULL, *display = NULL;
    int listener = -1;
    struct wl_client *client = NULL;
    struct helper *child = calloc(1, sizeof(*child));
    if (!child)
        return NULL;
    if (asprintf(&service, "wayland/wet-%d-%llu", getpid(),
                 (unsigned long long)++serial) < 0 ||
        asprintf(&display, "WAYLAND_DISPLAY=%s", service + strlen("wayland/")) <
            0)
        goto done;
    listener = port_listen(service);
    if (listener < 0)
        goto done;
    size_t count = 0;
    while (environ && environ[count])
        ++count;
    char **env = calloc(count + 2, sizeof(*env));
    if (!env)
        goto done;
    size_t n = 0;
    env[n++] = display;
    for (size_t i = 0; i < count; ++i)
        if (strncmp(environ[i], "WAYLAND_DISPLAY=", 16))
            env[n++] = environ[i];
    int status = port_spawn(argv[0], argv, env, &child->thread);
    free(env);
    if (status)
        goto done;
    struct aether_program_info info;
    if (aether_program_info(child->thread, &info))
        goto done;
    struct pollfd poller = {.fd = listener, .events = POLLIN};
    int64_t end = aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    for (;;) {
        int64_t left = end - aether_clock(AETHER_CLOCK_MONOTONIC);
        if (left <= 0 ||
            poll(&poller, 1, (int)((left + 999999) / 1000000)) <= 0)
            break;
        int peer = port_accept(listener);
        if (peer < 0)
            continue;
        if (port_peer(peer) != info.identifier) {
            close(peer);
            continue;
        }
        client = wl_client_create(ec->wl_display, peer);
        if (!client)
            close(peer);
        else {
            child->closed.notify = helper_closed;
            wl_client_add_destroy_listener(client, &child->closed);
        }
        break;
    }
done:
    if (!client) {
        if (child->thread) {
            aether_stop_thread(child->thread, 1);
            aether_destroy_handle(child->thread);
        }
        free(child);
    }
    if (listener >= 0)
        close(listener);
    free(service);
    free(display);
    return client;
}

struct wl_client *wet_client_start(struct weston_compositor *ec,
                                   const char *path) {
    if (!path || !*path)
        return NULL;
    return aether_launch_client(ec, (char *[]){(char *)path, NULL});
}
