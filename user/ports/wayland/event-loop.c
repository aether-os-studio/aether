#include "wayland-server-private.h"
#include "wayland-aether.h"
#include <aether/syscall.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <port-ipc.h>
#include <stdlib.h>
#include <unistd.h>

enum source_type { DESCRIPTOR, TIMER, IDLE, SIGNAL };

struct wl_event_loop {
    struct wl_list sources;
    struct wl_priv_signal destroy;
    struct pollfd *pollfds;
    size_t capacity;
    unsigned int dispatching;
};

struct wl_event_source {
    struct wl_list link;
    struct wl_event_loop *loop;
    enum source_type type;
    union {
        wl_event_loop_fd_func_t fd;
        wl_event_loop_timer_func_t timer;
        wl_event_loop_idle_func_t idle;
        wl_event_loop_signal_func_t signal;
    } callback;
    void *data;
    bool removed, check;
    int fd;
    uint32_t mask;
    size_t index;
    uint64_t deadline;
    struct device_port signal_port;
    struct wl_event_source *next_signal;
    int number;
    struct sigaction previous;
};

static struct wl_event_source *signals;

static uint64_t monotonic(void) {
    return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
}

WL_EXPORT struct wl_event_loop *wl_event_loop_create(void) {
    struct wl_event_loop *loop = calloc(1, sizeof(*loop));
    if (!loop)
        return NULL;
    wl_list_init(&loop->sources);
    wl_priv_signal_init(&loop->destroy);
    return loop;
}

static struct wl_event_source *add_source(struct wl_event_loop *loop,
                                          enum source_type type, void *data) {
    struct wl_event_source *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->loop = loop;
    s->type = type;
    s->fd = -1;
    s->index = SIZE_MAX;
    s->deadline = AETHER_WAIT_FOREVER;
    s->data = data;
    wl_list_insert(loop->sources.prev, &s->link);
    return s;
}

WL_EXPORT struct wl_event_source *
wl_event_loop_add_fd(struct wl_event_loop *loop, int fd, uint32_t mask,
                     wl_event_loop_fd_func_t func, void *data) {
    if (fcntl(fd, F_GETFD) < 0)
        return NULL;
    struct wl_event_source *s = add_source(loop, DESCRIPTOR, data);
    if (s) {
        s->callback.fd = func;
        s->fd = fd;
        s->mask = mask;
    }
    return s;
}

WL_EXPORT int wl_event_source_fd_update(struct wl_event_source *s,
                                        uint32_t mask) {
    if (s->type != DESCRIPTOR || s->removed) {
        errno = EINVAL;
        return -1;
    }
    s->mask = mask;
    return 0;
}

WL_EXPORT struct wl_event_source *
wl_event_loop_add_timer(struct wl_event_loop *loop,
                        wl_event_loop_timer_func_t func, void *data) {
    struct wl_event_source *s = add_source(loop, TIMER, data);
    if (s)
        s->callback.timer = func;
    return s;
}

WL_EXPORT int wl_event_source_timer_update_ns(struct wl_event_source *s,
                                              uint64_t ns) {
    if (s->type != TIMER || s->removed) {
        errno = EINVAL;
        return -1;
    }
    uint64_t now = monotonic();
    s->deadline = ns && ns < UINT64_MAX - now ? now + ns : AETHER_WAIT_FOREVER;
    return 0;
}

WL_EXPORT int wl_event_source_timer_update(struct wl_event_source *s, int ms) {
    if (ms < 0) {
        errno = EINVAL;
        return -1;
    }
    return wl_event_source_timer_update_ns(s, (uint64_t)ms * 1000000);
}

WL_EXPORT struct wl_event_source *
wl_event_loop_add_idle(struct wl_event_loop *loop,
                       wl_event_loop_idle_func_t func, void *data) {
    struct wl_event_source *s = add_source(loop, IDLE, data);
    if (s)
        s->callback.idle = func;
    return s;
}

static void notify_signal(int number) {
    for (struct wl_event_source *s = signals; s; s = s->next_signal)
        if (s->number == number)
            (void)aether_channel_send(
                s->signal_port.channel,
                &(struct aether_message){.cookie = number});
}

WL_EXPORT struct wl_event_source *
wl_event_loop_add_signal(struct wl_event_loop *loop, int number,
                         wl_event_loop_signal_func_t func, void *data) {
    for (struct wl_event_source *s = signals; s; s = s->next_signal)
        if (s->number == number) {
            errno = EEXIST;
            return NULL;
        }
    struct wl_event_source *s = add_source(loop, SIGNAL, data);
    if (!s)
        return NULL;
    s->callback.signal = func;
    s->mask = WL_EVENT_READABLE;
    s->number = number;
    if (device_port_open(&s->signal_port))
        goto fail;
    s->fd = port_queue_open(s->signal_port.queue, s->signal_port.mapping);
    if (s->fd < 0 ||
        sigaction(number, &(struct sigaction){.sa_handler = notify_signal},
                  &s->previous))
        goto fail;
    s->next_signal = signals;
    signals = s;
    return s;
fail:
    if (s->fd >= 0)
        close(s->fd);
    device_port_close(&s->signal_port);
    wl_list_remove(&s->link);
    free(s);
    return NULL;
}

WL_EXPORT void wl_event_source_check(struct wl_event_source *s) {
    s->check = true;
}

static void dispose(struct wl_event_source *s) {
    if (s->type == SIGNAL) {
        struct wl_event_source **link = &signals;
        while (*link != s)
            link = &(*link)->next_signal;
        *link = s->next_signal;
        sigaction(s->number, &s->previous, NULL);
        close(s->fd);
        device_port_close(&s->signal_port);
    }
    wl_list_remove(&s->link);
    free(s);
}

WL_EXPORT int wl_event_source_remove(struct wl_event_source *s) {
    if (s->loop->dispatching)
        s->removed = true;
    else
        dispose(s);
    return 0;
}

/* A callback may remove any other source, even the next one in the list. */
static void end_dispatch(struct wl_event_loop *loop) {
    if (--loop->dispatching)
        return;
    struct wl_event_source *s, *next;
    wl_list_for_each_safe(s, next, &loop->sources, link) if (s->removed)
        dispose(s);
}

WL_EXPORT void wl_event_loop_dispatch_idle(struct wl_event_loop *loop) {
    ++loop->dispatching;
    struct wl_event_source *s;
    wl_list_for_each(s, &loop->sources, link) {
        if (!s->removed && s->type == IDLE) {
            s->removed = true;
            s->callback.idle(s->data);
        }
    }
    end_dispatch(loop);
}

static int invoke(struct wl_event_source *s, uint32_t mask) {
    switch (s->type) {
    case DESCRIPTOR:
        return s->callback.fd(s->fd, mask, s->data);
    case TIMER:
        return s->callback.timer(s->data);
    case SIGNAL: {
        struct aether_completion message;
        aether_handle_t handle;
        if (aether_queue_receive(s->signal_port.queue, s->signal_port.mapping,
                                 &message, &handle) == AETHER_OK)
            return s->callback.signal(s->number, s->data);
        break;
    }
    case IDLE:
        break;
    }
    return 0;
}

WL_EXPORT int wl_event_loop_dispatch(struct wl_event_loop *loop, int timeout) {
    wl_event_loop_dispatch_idle(loop);
    uint64_t deadline = timeout < 0 ? AETHER_WAIT_FOREVER
                                    : monotonic() + (uint64_t)timeout * 1000000;
    struct wl_event_source *s;
    size_t count = 0;
    wl_list_for_each(s, &loop->sources, link) {
        if (s->removed)
            continue;
        if (s->deadline < deadline)
            deadline = s->deadline;
        if (s->fd >= 0)
            ++count;
    }
    if (count > loop->capacity || count < loop->capacity / 4) {
        if (count > SIZE_MAX / 2 / sizeof(*loop->pollfds)) {
            errno = EOVERFLOW;
            return -1;
        }
        struct pollfd *fds =
            count ? realloc(loop->pollfds, count * 2 * sizeof(*fds)) : NULL;
        if (count && !fds)
            return -1;
        if (!count)
            free(loop->pollfds);
        loop->pollfds = fds;
        loop->capacity = count * 2;
    }
    size_t i = 0;
    wl_list_for_each(s, &loop->sources, link) {
        if (s->removed || s->fd < 0)
            continue;
        s->index = i;
        loop->pollfds[i++] = (struct pollfd){
            .fd = s->fd,
            .events = ((s->mask & WL_EVENT_READABLE) ? POLLIN : 0) |
                      ((s->mask & WL_EVENT_WRITABLE) ? POLLOUT : 0)};
    }
    uint64_t now = monotonic();
    uint64_t ns = deadline > now ? deadline - now : 0;
    struct timespec delay = {ns / 1000000000, ns % 1000000000};
    if (ppoll(loop->pollfds, count,
              deadline == AETHER_WAIT_FOREVER ? NULL : &delay, NULL) < 0 &&
        errno != EINTR)
        return -1;
    now = monotonic();
    ++loop->dispatching;
    wl_list_for_each(s, &loop->sources, link) {
        if (!s->removed && s->type == TIMER && s->deadline <= now) {
            s->deadline = AETHER_WAIT_FOREVER;
            invoke(s, 0);
        }
    }
    wl_list_for_each(s, &loop->sources, link) {
        if (s->removed || s->index >= count)
            continue;
        short revents = loop->pollfds[s->index].revents;
        if (revents)
            invoke(s,
                   ((revents & POLLIN) ? WL_EVENT_READABLE : 0) |
                       ((revents & POLLOUT) ? WL_EVENT_WRITABLE : 0) |
                       ((revents & POLLHUP) ? WL_EVENT_HANGUP : 0) |
                       ((revents & (POLLERR | POLLNVAL)) ? WL_EVENT_ERROR : 0));
    }
    wl_event_loop_dispatch_idle(loop);
    bool again;
    do {
        again = false;
        wl_list_for_each(s, &loop->sources,
                         link) if (!s->removed && s->check && invoke(s, 0) > 0)
            again = true;
    } while (again);
    end_dispatch(loop);
    return 0;
}

WL_EXPORT int wl_event_loop_get_fd(struct wl_event_loop *loop) {
    /* There is no epoll descriptor for a set of independent native queues. */
    errno = ENOTSUP;
    return -1;
}

WL_EXPORT void wl_event_loop_add_destroy_listener(struct wl_event_loop *loop,
                                                  struct wl_listener *l) {
    wl_priv_signal_add(&loop->destroy, l);
}

WL_EXPORT struct wl_listener *
wl_event_loop_get_destroy_listener(struct wl_event_loop *loop,
                                   wl_notify_func_t func) {
    return wl_priv_signal_get(&loop->destroy, func);
}

WL_EXPORT void wl_event_loop_destroy(struct wl_event_loop *loop) {
    wl_priv_signal_final_emit(&loop->destroy, loop);
    struct wl_event_source *s, *next;
    wl_list_for_each_safe(s, next, &loop->sources, link) dispose(s);
    free(loop->pollfds);
    free(loop);
}
