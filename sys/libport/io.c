#include "port.h"
#include <aether/lock.h>
#include <aether/ring.h>
#include <aether/tty.h>
#include <dirent.h>
#include <limits.h>
#include <signal.h>
#include <poll.h>
#include <termios.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/stat.h>

/* A descriptor is local to a port. Only the position or pipe cursors need
 * to follow duplicates across a process boundary. */
enum kind { TERMINAL, DISCARD, REGULAR, DIRECTORY, PIPE_SOURCE, PIPE_SINK };
struct state {
    struct ulock lock;
    uint64_t offset;
    _Atomic uint32_t read_closed, write_closed, changed;
    size_t head, used;
    unsigned char bytes[];
};

struct record {
    int fd, flags;
    enum kind kind;
    uint64_t id;
    aether_handle_t state, data, guard;
    size_t mapped;
};

struct slot {
    struct slot *next;
    struct record r;
    struct state *shared;
    void *view;
    size_t length;
};

struct startup {
    size_t count, path_length, children;
    struct port_signals signals;
    uint64_t reaped_ns;
    pid_t parent, group;
    mode_t mask;
    struct record descriptors[];
};

static struct slot *slots;
static char *cwd;
static mode_t creation_mask = 0022;
static struct device_session console, tree;
static struct device_lane *input, *output;

static int connect_console(void) {
    if (console.channel)
        return 0;
    int status =
        device_connect(&console, aether_entry_bootstrap()->endpoint, "tty/0",
                       TTY_PROTOCOL, TTY_OUTPUT | TTY_INPUT, TTY_SETTINGS);
    if (!status)
        status = device_attach(&console, TTY_INPUT, DEVICE_FROM_DRIVER,
                               AETHER_PAGE_SIZE, &input);
    if (!status)
        status = device_attach(&console, TTY_OUTPUT, DEVICE_TO_DRIVER,
                               AETHER_PAGE_SIZE * 4, &output);
    if (status)
        device_disconnect(&console);
    return port_status(status);
}

struct device_session *port_tree(void) {
    if (!tree.channel)
        port_status(tree_connect(&tree, aether_entry_bootstrap()->endpoint,
                                 "fs/root", 0));
    return &tree;
}

static uint32_t input_mode = TTY_DEFAULT;

static int focus(void) {
    struct device_rpc request = {.method = TTY_FOCUS};
    int status = device_control(&console, &request);
    if (!status)
        input_mode = (uint32_t)request.arg[0];
    return status;
}

static void release_focus(void) {
    (void)device_control(&console, &(struct device_rpc){.method = TTY_RELEASE});
}

static ssize_t terminal_input(void *buffer, size_t capacity, int flags) {
    if (connect_console())
        return -1;
    void *span;
    size_t bytes;
    int status = device_span(input, &span, &bytes);
    if (status == AETHER_BUSY) {
        status = focus();
        if (status)
            return port_status(status);
        while ((status = device_span(input, &span, &bytes)) == AETHER_BUSY) {
            if (flags & O_NONBLOCK) {
                release_focus();
                return port_error(EAGAIN);
            }
            uint64_t deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                UINT64_C(500000000);
            status = device_wait(input, port_deadline(deadline));
            if (status == AETHER_TIMED_OUT) {
                if (port_timer_check()) {
                    release_focus();
                    return -1;
                }
                status = aether_channel_status(console.channel);
            }
            if (status) {
                release_focus();
                return port_status(status);
            }
        }
    }
    if (status)
        return port_status(status);
    if (bytes > capacity)
        bytes = capacity;
    memcpy(buffer, span, bytes);
    (void)device_advance(input, bytes);
    unsigned char last = ((unsigned char *)buffer)[bytes - 1];
    if (last == 3 && (input_mode & TTY_SIGNALS)) {
        raise(SIGINT);
        return port_error(EINTR);
    }
    return (ssize_t)(bytes - (last == 4 && (input_mode & TTY_CANONICAL)));
}

static ssize_t terminal_output(const void *buffer, size_t bytes) {
    if (connect_console())
        return -1;
    size_t used = 0;
    while (used < bytes) {
        void *span;
        size_t available;
        int status = device_span(output, &span, &available);
        if (status == AETHER_OK) {
            if (available > bytes - used)
                available = bytes - used;
            memcpy(span, (const uint8_t *)buffer + used, available);
            status = device_advance(output, available);
            if (status)
                return port_status(status);
            used += available;
        } else if (status != AETHER_BUSY)
            return port_status(status);
        do {
            status = device_control(&console,
                                    &(struct device_rpc){.method = TTY_FLUSH});
            if (status == AETHER_BUSY)
                (void)aether_wait_queues(
                    NULL, 0,
                    (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                        UINT64_C(1000000));
        } while (status == AETHER_BUSY);
        if (status)
            return port_status(status);
    }
    return (ssize_t)used;
}

static struct slot **find(int fd) {
    struct slot **link = &slots;
    while (*link && (*link)->r.fd < fd)
        link = &(*link)->next;
    return link;
}

static struct slot *lookup(int fd) {
    struct slot *s = *find(fd);
    if (s && s->r.fd == fd)
        return s;
    errno = EBADF;
    return NULL;
}

static bool is_pipe(const struct slot *s) {
    return s->r.kind == PIPE_SOURCE || s->r.kind == PIPE_SINK;
}

static void release(struct slot *s) {
    if (s->shared)
        (void)aether_unmap(0, (uintptr_t)s->shared, s->r.mapped);
    if (s->view)
        (void)aether_unmap(0, (uintptr_t)s->view, s->length);
    if (s->r.guard)
        (void)aether_destroy_handle(s->r.guard);
    if (s->r.data)
        (void)aether_destroy_handle(s->r.data);
    if (s->r.state)
        (void)aether_destroy_handle(s->r.state);
    free(s);
}

static int install(struct record record) {
    struct slot *s = calloc(1, sizeof(*s));
    if (!s) {
        if (record.guard)
            (void)aether_destroy_handle(record.guard);
        if (record.data)
            (void)aether_destroy_handle(record.data);
        if (record.state)
            (void)aether_destroy_handle(record.state);
        return port_error(ENOMEM);
    }
    s->r = record;
    if (record.state) {
        int64_t address = aether_map_any(0, record.state, 0, record.mapped,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (address < 0) {
            release(s);
            return port_status((int)address);
        }
        s->shared = (void *)(uintptr_t)address;
        if (is_pipe(s) && !s->r.guard) {
            _Atomic uint32_t *word = s->r.kind == PIPE_SOURCE
                                         ? &s->shared->read_closed
                                         : &s->shared->write_closed;
            int64_t guard = aether_futex_guard((uint32_t *)word);
            if (guard < 0) {
                release(s);
                return port_status((int)guard);
            }
            s->r.guard = (aether_handle_t)guard;
        }
    }
    struct slot **link = find(record.fd);
    while (*link && (*link)->r.fd == s->r.fd) {
        if (s->r.fd == INT_MAX) {
            release(s);
            return port_error(EMFILE);
        }
        ++s->r.fd;
        link = &(*link)->next;
    }
    s->next = *link;
    *link = s;
    return s->r.fd;
}

int close(int fd) {
    struct slot **link = find(fd);
    struct slot *s = *link;
    if (!s || s->r.fd != fd)
        return port_error(EBADF);
    *link = s->next;
    release(s);
    return 0;
}

void port_close_all(void) {
    while (slots)
        close(slots->r.fd);
    device_disconnect(&console);
    device_disconnect(&tree);
    free(cwd);
    cwd = NULL;
}

void port_fork_child(void) {
    aether_channel_fork_child();
    device_abandon(&tree);
    device_abandon(&console);
    input = output = NULL;
}

static int copy_handles(struct record *r, aether_handle_t target) {
    uint32_t rights = AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER |
                      AETHER_RIGHT_READ | AETHER_RIGHT_MAP;
    if (r->state) {
        int64_t handle = aether_duplicate_handle(r->state, target,
                                                 rights | AETHER_RIGHT_WRITE);
        if (handle < 0)
            return (int)handle;
        r->state = (aether_handle_t)handle;
    }
    if (r->guard) {
        int64_t handle = aether_duplicate_handle(
            r->guard, target, AETHER_RIGHT_DUPLICATE | AETHER_RIGHT_TRANSFER);
        if (handle < 0) {
            if (!target && r->state)
                (void)aether_destroy_handle(r->state);
            return (int)handle;
        }
        r->guard = (aether_handle_t)handle;
    }
    if (r->data) {
        if (r->flags & O_ACCMODE)
            rights |= AETHER_RIGHT_WRITE;
        int64_t handle = aether_duplicate_handle(r->data, target, rights);
        if (handle < 0) {
            if (!target && r->state)
                (void)aether_destroy_handle(r->state);
            return (int)handle;
        }
        r->data = (aether_handle_t)handle;
    }
    return AETHER_OK;
}

static int duplicate(struct slot *s, int minimum, bool cloexec) {
    if (minimum < 0)
        return port_error(EINVAL);
    struct record r = s->r;
    r.fd = minimum;
    r.flags = (r.flags & ~O_CLOEXEC) | (cloexec ? O_CLOEXEC : 0);
    int status = copy_handles(&r, 0);
    return status ? port_status(status) : install(r);
}

int dup(int fd) {
    struct slot *s = lookup(fd);
    return s ? duplicate(s, 0, false) : -1;
}

int dup2(int fd, int to) {
    struct slot *s = lookup(fd);
    if (!s || to < 0)
        return port_error(EBADF);
    if (fd == to)
        return fd;
    struct slot **dest = find(to);
    if (*dest && (*dest)->r.fd == to)
        close(to);
    return duplicate(s, to, false);
}

int fcntl(int fd, int command, ...) {
    struct slot *s = lookup(fd);
    if (!s)
        return -1;
    if (command == F_GETFD)
        return (s->r.flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    if (command == F_GETFL)
        return s->r.flags & ~O_CLOEXEC;
    va_list ap;
    va_start(ap, command);
    int value = va_arg(ap, int);
    va_end(ap);
    switch (command) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
        return duplicate(s, value, command == F_DUPFD_CLOEXEC);
    case F_SETFD:
        s->r.flags =
            (s->r.flags & ~O_CLOEXEC) | ((value & FD_CLOEXEC) ? O_CLOEXEC : 0);
        return 0;
    case F_SETFL:
        s->r.flags = (s->r.flags & ~(O_APPEND | O_NONBLOCK)) |
                     (value & (O_APPEND | O_NONBLOCK));
        return 0;
    default:
        return port_error(EINVAL);
    }
}

int isatty(int fd) {
    struct slot *s = lookup(fd);
    return s && s->r.kind == TERMINAL;
}
char *ttyname(int fd) { return isatty(fd) ? "/dev/tty" : NULL; }

int tcgetattr(int fd, struct termios *attrs) {
    if (!isatty(fd))
        return port_error(ENOTTY);
    if (connect_console())
        return -1;
    struct device_rpc rpc = {.method = TTY_DESCRIBE};
    if (port_status(device_control(&console, &rpc)))
        return -1;
    uint32_t mode = (uint32_t)rpc.arg[0];
    *attrs = (struct termios){
        .c_iflag = (mode & TTY_ICRNL) ? ICRNL : 0,
        .c_oflag = (mode & TTY_CRLF) ? OPOST | ONLCR : 0,
        .c_cflag = CS8,
        .c_lflag = ((mode & TTY_ECHO) ? ECHO : 0) |
                   ((mode & TTY_SIGNALS) ? ISIG : 0) |
                   ((mode & TTY_CANONICAL) ? ICANON : 0),
        .c_cc = {
            [VINTR] = 3, [VEOF] = 4, [VERASE] = 127, [VKILL] = 21, [VMIN] = 1}};
    return 0;
}

int tcsetattr(int fd, int action, const struct termios *attrs) {
    if (!isatty(fd))
        return port_error(ENOTTY);
    if (action != TCSANOW && action != TCSADRAIN && action != TCSAFLUSH)
        return port_error(EINVAL);
    if (connect_console())
        return -1;
    if (!(attrs->c_lflag & ICANON) &&
        (attrs->c_cc[VMIN] != 1 || attrs->c_cc[VTIME]))
        return port_error(ENOTSUP);
    if (action != TCSANOW &&
        port_status(device_control(&console,
                                   &(struct device_rpc){.method = TTY_FLUSH})))
        return -1;
    uint32_t mode = ((attrs->c_lflag & ECHO) ? TTY_ECHO : 0) |
                    ((attrs->c_lflag & ISIG) ? TTY_SIGNALS : 0) |
                    ((attrs->c_lflag & ICANON) ? TTY_CANONICAL : 0) |
                    ((attrs->c_iflag & ICRNL) ? TTY_ICRNL : 0);
    if ((attrs->c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR))
        mode |= TTY_CRLF;
    struct device_rpc rpc = {.method = TTY_CONFIGURE,
                             .arg = {mode, action == TCSAFLUSH}};
    if (port_status(device_control(&console, &rpc)))
        return -1;
    input_mode = mode;
    if (action == TCSAFLUSH) {
        void *span;
        size_t length;
        while (device_span(input, &span, &length) == AETHER_OK)
            device_advance(input, length);
    }
    return 0;
}

int ioctl(int fd, unsigned long request, ...) {
    if (!isatty(fd) || request != TIOCGWINSZ)
        return port_error(ENOTTY);
    va_list ap;
    va_start(ap, request);
    struct winsize *size = va_arg(ap, struct winsize *);
    va_end(ap);
    if (connect_console())
        return -1;
    struct device_rpc rpc = {.method = TTY_DESCRIBE};
    int status = device_control(&console, &rpc);
    if (!status)
        *size = (struct winsize){.ws_col = (unsigned short)rpc.arg[1],
                                 .ws_row = (unsigned short)rpc.arg[2]};
    return port_status(status);
}

/* Only transferable handles cross exec. No pointers or process-local IPC
 * sessions are kept in the startup object. */
int64_t port_inherit(aether_handle_t target, void *context) {
    (void)context;
    size_t count = 0;
    for (struct slot *s = slots; s; s = s->next)
        if (!(s->r.flags & O_CLOEXEC))
            ++count;
    size_t path = strlen(cwd) + 1;
    if (count >
        (SIZE_MAX - sizeof(struct startup) - path) / sizeof(struct record))
        return AETHER_LIMIT;
    size_t bytes =
        sizeof(struct startup) + count * sizeof(struct record) + path;
    size_t children = port_child_count();
    if (children > (SIZE_MAX - bytes) / sizeof(aether_handle_t))
        return AETHER_LIMIT;
    bytes += children * sizeof(aether_handle_t);
    struct startup *args = calloc(1, bytes);
    if (!args)
        return AETHER_NO_MEMORY;
    *args = (struct startup){.count = count,
                             .path_length = path,
                             .parent = port_parent,
                             .group = port_group,
                             .children = children,
                             .reaped_ns = port_reaped_ns,
                             .mask = creation_mask};
    port_signal_save(&args->signals);
    size_t i = 0;
    int64_t result = AETHER_OK;
    for (struct slot *s = slots; s; s = s->next) {
        if (s->r.flags & O_CLOEXEC)
            continue;
        args->descriptors[i] = s->r;
        result = copy_handles(&args->descriptors[i++], target);
        if (result)
            goto done;
    }
    aether_handle_t *anchors = (void *)(args->descriptors + count);
    result = port_save_children(target, anchors);
    if (result)
        goto done;
    memcpy(anchors + children, cwd, path);
    result = aether_memory_create(bytes, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (result >= 0) {
        aether_handle_t memory = (aether_handle_t)result;
        result = aether_memory_write(memory, 0, args, bytes);
        if (!result)
            result = aether_duplicate_handle(memory, target, AETHER_RIGHT_READ);
        (void)aether_destroy_handle(memory);
    }
done:
    free(args);
    return result;
}

int port_io_init(const struct aether_bootstrap *boot) {
    if (!boot->startup) {
        cwd = strdup("/");
        if (!cwd)
            return -1;
        for (int fd = 0; fd <= 2; ++fd)
            if (install((struct record){.fd = fd,
                                        .kind = TERMINAL,
                                        .flags = fd ? O_WRONLY : O_RDONLY}) < 0)
                return -1;
        return 0;
    }
    struct startup header;
    if (aether_memory_read(boot->startup, 0, &header, sizeof(header)) ||
        !header.path_length ||
        header.count > (SIZE_MAX - sizeof(header)) / sizeof(struct record))
        return -1;
    port_parent = header.parent;
    port_group = header.group;
    port_reaped_ns = header.reaped_ns;
    port_signal_restore(&header.signals);
    creation_mask = header.mask;
    size_t offset = sizeof(header);
    for (size_t i = 0; i < header.count; ++i) {
        struct record record;
        if (aether_memory_read(boot->startup, offset, &record,
                               sizeof(record)) ||
            record.fd < 0 ||
            (record.state && record.mapped < sizeof(struct state)) ||
            install(record) != record.fd)
            return -1;
        offset += sizeof(record);
    }
    if (header.children > (SIZE_MAX - offset) / sizeof(aether_handle_t) ||
        port_restore_children(boot->startup, offset, header.children))
        return -1;
    offset += header.children * sizeof(aether_handle_t);
    cwd = malloc(header.path_length);
    if (!cwd ||
        aether_memory_read(boot->startup, offset, cwd, header.path_length) ||
        cwd[header.path_length - 1])
        return -1;
    (void)aether_destroy_handle(boot->startup);
    return 0;
}

int pipe(int *ends) {
    size_t length = AETHER_PAGE_SIZE + PIPE_BUF;
    int64_t memory = aether_memory_create_shared(length, AETHER_PROT_READ |
                                                             AETHER_PROT_WRITE);
    if (memory < 0)
        return port_status((int)memory);
    struct record rec = {.kind = PIPE_SOURCE,
                         .flags = O_RDONLY,
                         .state = (aether_handle_t)memory,
                         .mapped = length};
    ends[0] = install(rec);
    if (ends[0] < 0)
        return -1;
    rec.kind = PIPE_SINK;
    rec.flags = O_WRONLY;
    int result = copy_handles(&rec, 0);
    if (!result) {
        ends[1] = install(rec);
        if (ends[1] >= 0)
            return 0;
    }
    close(ends[0]);
    return result ? port_status(result) : -1;
}

static ssize_t pipe_transfer(struct slot *s, void *buffer, size_t length) {
    struct state *p = s->shared;
    const size_t capacity = s->r.mapped - sizeof(*p);
    bool producing = s->r.kind == PIPE_SINK;
    for (;;) {
        uint32_t seen = atomic_load(&p->changed);
        ulock_lock(&p->lock);
        size_t available = producing ? capacity - p->used : p->used;
        if (producing && atomic_load(&p->read_closed)) {
            ulock_unlock(&p->lock);
            raise(SIGPIPE);
            return port_error(EPIPE);
        }
        if (available &&
            (!producing || length > PIPE_BUF || length <= available)) {
            size_t at = producing ? (p->head + p->used) % capacity : p->head;
            size_t count = length < available ? length : available;
            size_t part = count < capacity - at ? count : capacity - at;
            uint8_t *tail = (uint8_t *)buffer + part;
            if (producing) {
                memcpy(p->bytes + at, buffer, part);
                memcpy(p->bytes, tail, count - part);
                p->used += count;
            } else {
                memcpy(buffer, p->bytes + at, part);
                memcpy(tail, p->bytes, count - part);
                p->head = (at + count) % capacity;
                p->used -= count;
            }
            ulock_unlock(&p->lock);
            aether_ring_notify(&p->changed);
            return (ssize_t)count;
        }
        bool eof = !producing && atomic_load(&p->write_closed);
        ulock_unlock(&p->lock);
        if (eof)
            return 0;
        if (s->r.flags & O_NONBLOCK)
            return port_error(EAGAIN);
        /* The guard is held by the opposite endpoint's descriptors.
         * Closing the final handle, including on a fault or exec, wakes us. */
        uint32_t expected = aether_ring_arm(&p->changed);
        if ((seen | AETHER_RING_WAITERS) != expected)
            continue;
        struct aether_futex_wait wake[] = {
            {.address = (uintptr_t)&p->changed, .expected = expected},
            {.address =
                 (uintptr_t)(producing ? &p->read_closed : &p->write_closed)}};
        int status = aether_futex_wait_many(wake, sizeof(wake) / sizeof(*wake),
                                            port_deadline(AETHER_WAIT_FOREVER));
        if (port_timer_check())
            return -1;
        if (status && status != AETHER_BUSY && status != AETHER_TIMED_OUT)
            return port_status(status);
    }
}

/* Sample each object after arming its wakeup. If a peer changes a
 * generation between the sample and the syscall, the wait will retry. */
static int wait_ready(struct pollfd *fds, nfds_t count, uint64_t deadline,
                      struct aether_futex_wait *words) {
    for (;;) {
        int ready = 0;
        size_t n = 0;
        bool focused = false, contended = false;
        for (size_t i = 0; i < count; ++i) {
            struct pollfd *fd = &fds[i];
            fd->revents = 0;
            if (fd->fd < 0)
                continue;
            struct slot *s = lookup(fd->fd);
            if (!s)
                fd->revents = POLLNVAL;
            else if (is_pipe(s)) {
                struct state *p = s->shared;
                words[n++] = (struct aether_futex_wait){
                    .address = (uintptr_t)&p->changed,
                    .expected = aether_ring_arm(&p->changed)};
                words[n++] = (struct aether_futex_wait){
                    .address = (uintptr_t)(s->r.kind == PIPE_SOURCE
                                               ? &p->write_closed
                                               : &p->read_closed)};
                ulock_lock(&p->lock);
                if (s->r.kind == PIPE_SOURCE) {
                    if (p->used)
                        fd->revents |= fd->events & POLLIN;
                    if (atomic_load(&p->write_closed))
                        fd->revents |= POLLHUP;
                } else if (atomic_load(&p->read_closed))
                    fd->revents |= POLLERR;
                else if (p->used < s->r.mapped - sizeof(*p))
                    fd->revents |= fd->events & POLLOUT;
                ulock_unlock(&p->lock);
            } else if (s->r.kind == TERMINAL) {
                fd->revents = fd->events & POLLOUT;
                if (fd->events & POLLIN) {
                    void *data;
                    size_t length;
                    if (connect_console())
                        fd->revents |= POLLERR;
                    else {
                        int status = device_span(input, &data, &length);
                        if (status == AETHER_BUSY && !focused) {
                            status = focus();
                            contended = status == AETHER_BUSY;
                            if (!status) {
                                focused = true;
                                device_arm(input, &words[n]);
                                n += DEVICE_WAIT_WORDS;
                                status = device_span(input, &data, &length);
                            }
                        }
                        if (status == AETHER_OK)
                            fd->revents |= POLLIN;
                        else if (status != AETHER_BUSY)
                            fd->revents |= POLLERR;
                    }
                }
            } else
                fd->revents = fd->events & (POLLIN | POLLOUT);
            if (fd->revents)
                ++ready;
        }
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        int status = AETHER_OK;
        if (!ready && now < deadline) {
            uint64_t until = port_deadline(deadline);
            /* No futex can report that another session dropped focus. */
            if (contended && until > now + UINT64_C(10000000))
                until = now + UINT64_C(10000000);
            if (!n && until == AETHER_WAIT_FOREVER)
                until = now + UINT64_C(1000000000);
            status = n ? aether_futex_wait_many(words, n, until)
                       : aether_wait_queues(NULL, 0, until);
        }
        if (focused) {
            device_disarm(input);
            release_focus();
        }
        if (ready || now >= deadline)
            return ready;
        if (port_timer_check())
            return -1;
        if (status && status != AETHER_BUSY && status != AETHER_TIMED_OUT)
            return port_status(status);
    }
}

int ppoll(struct pollfd *fds, nfds_t count, const struct timespec *timeout,
          const sigset_t *mask) {
    uint64_t deadline = AETHER_WAIT_FOREVER;
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 ||
            timeout->tv_nsec >= 1000000000)
            return port_error(EINVAL);
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if ((uint64_t)timeout->tv_sec <=
            (UINT64_MAX - now - timeout->tv_nsec) / 1000000000)
            deadline =
                now + (uint64_t)timeout->tv_sec * 1000000000 + timeout->tv_nsec;
    }
    if (count && !fds)
        return port_error(EFAULT);
    size_t per_fd = DEVICE_WAIT_WORDS > 2 ? DEVICE_WAIT_WORDS : 2;
    if (count > INT_MAX ||
        count > SIZE_MAX / per_fd / sizeof(struct aether_futex_wait))
        return port_error(EINVAL);
    struct aether_futex_wait *words =
        count ? malloc(count * per_fd * sizeof(*words)) : NULL;
    if (count && !words)
        return port_error(ENOMEM);
    sigset_t old;
    if (mask)
        sigprocmask(SIG_SETMASK, mask, &old);
    int result = wait_ready(fds, count, deadline, words);
    free(words);
    if (mask)
        sigprocmask(SIG_SETMASK, &old, NULL);
    return result;
}

int poll(struct pollfd *fds, nfds_t count, int milliseconds) {
    struct timespec delay = {milliseconds / 1000,
                             (milliseconds % 1000) * 1000000L};
    return ppoll(fds, count, milliseconds < 0 ? NULL : &delay, NULL);
}

char *port_path(const char *path) {
    if (!path || !*path) {
        errno = ENOENT;
        return NULL;
    }
    if (*path == '/')
        return strdup(path);
    char *absolute;
    if (asprintf(&absolute, "%s%s%s", cwd, cwd[1] ? "/" : "", path) < 0)
        return NULL;
    return absolute;
}

static int resolve(const char *path, bool follow, struct tree_info *info) {
    char *absolute = port_path(path);
    if (!absolute)
        return -1;
    int status = tree_lookup(port_tree(), absolute, follow, info);
    free(absolute);
    return port_status(status);
}

mode_t umask(mode_t mask) {
    mode_t old = creation_mask;
    creation_mask = mask & 0777;
    return old;
}

int open(const char *path, int flags, ...) {
    struct record r = {.flags = flags};
    if (!strcmp(path, "/dev/tty") || !strcmp(path, "/dev/null")) {
        r.kind = !strcmp(path, "/dev/tty") ? TERMINAL : DISCARD;
        return install(r);
    }
    struct tree_info info;
    if (resolve(path, !(flags & O_NOFOLLOW), &info)) {
        if (errno != ENOENT || !(flags & O_CREAT))
            return -1;
        va_list ap;
        va_start(ap, flags);
        unsigned mode = va_arg(ap, unsigned);
        va_end(ap);
        char *absolute = port_path(path);
        if (!absolute)
            return -1;
        int status =
            tree_create(port_tree(), absolute,
                        TREE_REGULAR | (mode & 0777 & ~creation_mask), &info);
        free(absolute);
        if (status)
            return port_status(status);
    } else if ((flags & O_CREAT) && (flags & O_EXCL))
        return port_error(EEXIST);
    bool writing = (flags & O_ACCMODE) != O_RDONLY;
    r.id = info.id;
    if ((info.mode & TREE_KIND) == TREE_DIRECTORY) {
        if (writing)
            return port_error(EISDIR);
        r.kind = DIRECTORY;
        return install(r);
    }
    if (flags & O_DIRECTORY)
        return port_error(ENOTDIR);
    if ((info.mode & TREE_KIND) == TREE_LINK)
        return port_error(ELOOP);
    if (writing && (flags & O_TRUNC) &&
        port_status(tree_resize(&tree, r.id, 0)))
        return -1;
    int64_t data = tree_map(&tree, r.id, writing);
    if (data < 0)
        return port_status((int)data);
    int64_t state = aether_memory_create_shared(
        AETHER_PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (state < 0) {
        (void)aether_destroy_handle((aether_handle_t)data);
        return port_status((int)state);
    }
    r.kind = REGULAR;
    r.data = (aether_handle_t)data;
    r.state = (aether_handle_t)state;
    r.mapped = AETHER_PAGE_SIZE;
    return install(r);
}

static ssize_t transfer(struct slot *s, void *buffer, size_t bytes,
                        bool writing) {
    struct state *state = s->shared;
    ulock_lock(&state->lock);
    struct tree_info info;
    int status = tree_describe(port_tree(), s->r.id, &info);
    if (status)
        goto error;
    uint64_t at =
        writing && (s->r.flags & O_APPEND) ? info.size : state->offset;
    if (!writing && at >= info.size) {
        ulock_unlock(&state->lock);
        return 0;
    }
    if (!writing && bytes > info.size - at)
        bytes = (size_t)(info.size - at);
    if (at > SIZE_MAX - AETHER_PAGE_SIZE ||
        bytes > SIZE_MAX - at - AETHER_PAGE_SIZE) {
        status = AETHER_LIMIT;
        goto error;
    }
    size_t end = (size_t)at + bytes;
    if (writing && end > info.size) {
        status = tree_resize(&tree, s->r.id, end);
        if (status)
            goto error;
        info.size = end;
    }
    if (s->length < end) {
        size_t length = ((size_t)info.size + AETHER_PAGE_SIZE - 1) &
                        ~(size_t)(AETHER_PAGE_SIZE - 1);
        int64_t view = aether_map_any(
            0, s->r.data, 0, length,
            AETHER_PROT_READ |
                ((s->r.flags & O_ACCMODE) ? AETHER_PROT_WRITE : 0U));
        if (view < 0) {
            status = (int)view;
            goto error;
        }
        if (s->view)
            (void)aether_unmap(0, (uintptr_t)s->view, s->length);
        s->view = (void *)(uintptr_t)view;
        s->length = length;
    }
    if (writing)
        memcpy((uint8_t *)s->view + at, buffer, bytes);
    else
        memcpy(buffer, (const uint8_t *)s->view + at, bytes);
    state->offset = end;
    ulock_unlock(&state->lock);
    return (ssize_t)bytes;
error:
    ulock_unlock(&state->lock);
    return port_status(status);
}

ssize_t read(int fd, void *buffer, size_t bytes) {
    struct slot *s = lookup(fd);
    if (!s || (s->r.flags & O_ACCMODE) == O_WRONLY)
        return port_error(EBADF);
    if (!bytes)
        return 0;
    switch (s->r.kind) {
    case TERMINAL:
        return terminal_input(buffer, bytes, s->r.flags);
    case DISCARD:
        return 0;
    case PIPE_SOURCE:
        return pipe_transfer(s, buffer, bytes);
    case REGULAR:
        return transfer(s, buffer, bytes, false);
    default:
        return port_error(EISDIR);
    }
}

ssize_t write(int fd, const void *buffer, size_t bytes) {
    struct slot *s = lookup(fd);
    if (!s || (s->r.flags & O_ACCMODE) == O_RDONLY)
        return port_error(EBADF);
    if (!bytes)
        return 0;
    switch (s->r.kind) {
    case TERMINAL:
        return terminal_output(buffer, bytes);
    case DISCARD:
        return (ssize_t)bytes;
    case PIPE_SINK:
        return pipe_transfer(s, (void *)buffer, bytes);
    case REGULAR:
        return transfer(s, (void *)buffer, bytes, true);
    default:
        return port_error(EBADF);
    }
}

off_t lseek(int fd, off_t offset, int whence) {
    struct slot *s = lookup(fd);
    if (!s)
        return -1;
    if (s->r.kind != REGULAR)
        return port_error(ESPIPE);
    if (whence != SEEK_END && whence != SEEK_CUR && whence != SEEK_SET)
        return port_error(EINVAL);
    struct tree_info info;
    if (whence == SEEK_END &&
        port_status(tree_describe(port_tree(), s->r.id, &info)))
        return -1;
    ulock_lock(&s->shared->lock);
    off_t base = whence == SEEK_END   ? (off_t)info.size
                 : whence == SEEK_CUR ? (off_t)s->shared->offset
                                      : 0;
    if (__builtin_add_overflow(base, offset, &offset) || offset < 0)
        offset = port_error(EINVAL);
    else
        s->shared->offset = (uint64_t)offset;
    ulock_unlock(&s->shared->lock);
    return offset;
}

int ftruncate(int fd, off_t size) {
    struct slot *s = lookup(fd);
    if (!s || !(s->r.flags & O_ACCMODE))
        return port_error(EBADF);
    if (s->r.kind != REGULAR || size < 0)
        return port_error(EINVAL);
    return port_status(tree_resize(port_tree(), s->r.id, (uint64_t)size));
}

static void describe(struct stat *st, const struct tree_info *info) {
    *st = (struct stat){.st_ino = info->id,
                        .st_mode = info->mode,
                        .st_nlink = 1,
                        .st_size = (off_t)info->size,
                        .st_blksize = AETHER_PAGE_SIZE,
                        .st_blocks = (blkcnt_t)((info->size + 511) / 512)};
    st->st_mtime = st->st_atime = st->st_ctime = (time_t)info->modified;
}

static int path_info(const char *path, bool follow, struct stat *st) {
    if (!strcmp(path, "/dev/null") || !strcmp(path, "/dev/tty")) {
        *st = (struct stat){.st_mode = S_IFCHR | 0666, .st_nlink = 1};
        return 0;
    }
    struct tree_info info;
    if (resolve(path, follow, &info))
        return -1;
    describe(st, &info);
    return 0;
}
int stat(const char *path, struct stat *st) {
    return path_info(path, true, st);
}
int lstat(const char *path, struct stat *st) {
    return path_info(path, false, st);
}

int fstat(int fd, struct stat *st) {
    struct slot *s = lookup(fd);
    if (!s)
        return -1;
    if (s->r.id) {
        struct tree_info info;
        if (port_status(tree_describe(port_tree(), s->r.id, &info)))
            return -1;
        describe(st, &info);
    } else
        *st = (struct stat){.st_mode = (is_pipe(s) ? S_IFIFO : S_IFCHR) | 0666,
                            .st_nlink = 1,
                            .st_blksize = AETHER_PAGE_SIZE};
    return 0;
}
int access(const char *path, int mode) {
    struct stat st;
    if (stat(path, &st))
        return -1;
    if ((mode & X_OK) && !(st.st_mode & 0111))
        return port_error(EACCES);
    if ((mode & W_OK) && S_ISREG(st.st_mode)) {
        int64_t handle = tree_map(&tree, st.st_ino, true);
        if (handle < 0)
            return port_status((int)handle);
        (void)aether_destroy_handle((aether_handle_t)handle);
    }
    return 0;
}
int faccessat(int fd, const char *path, int mode, int flags) {
    (void)flags;
    return fd == AT_FDCWD || *path == '/' ? access(path, mode)
                                          : port_error(ENOTSUP);
}

int chmod(const char *path, mode_t mode) {
    struct tree_info info;
    if (resolve(path, true, &info))
        return -1;
    return port_status(tree_set_mode(port_tree(), info.id, mode & 07777));
}

int fchmod(int fd, mode_t mode) {
    struct slot *s = lookup(fd);
    if (!s)
        return -1;
    if (!s->r.id)
        return port_error(ENOTSUP);
    return port_status(tree_set_mode(port_tree(), s->r.id, mode & 07777));
}

int mkdir(const char *path, mode_t mode) {
    char *name = port_path(path);
    if (!name)
        return -1;
    struct tree_info info;
    int status =
        tree_create(port_tree(), name,
                    TREE_DIRECTORY | (mode & 0777 & ~creation_mask), &info);
    free(name);
    return port_status(status);
}

static int remove_path(const char *path, bool directory) {
    char *name = port_path(path);
    if (!name)
        return -1;
    int status = tree_remove(port_tree(), name, directory);
    free(name);
    return port_status(status);
}
int unlink(const char *path) { return remove_path(path, false); }
int rmdir(const char *path) { return remove_path(path, true); }
int remove(const char *path) {
    struct stat st;
    return lstat(path, &st) ? -1 : remove_path(path, S_ISDIR(st.st_mode));
}
int rename(const char *old, const char *path) {
    struct tree_info info;
    if (resolve(old, false, &info))
        return -1;
    char *name = port_path(path);
    if (!name)
        return -1;
    int status = tree_move(&tree, info.id, name);
    free(name);
    return port_status(status);
}

ssize_t readlink(const char *path, char *buffer, size_t size) {
    struct tree_info info;
    if (resolve(path, false, &info))
        return -1;
    if (!S_ISLNK(info.mode))
        return port_error(EINVAL);
    if (size > info.size)
        size = (size_t)info.size;
    int64_t handle = tree_map(&tree, info.id, false);
    if (handle < 0)
        return port_status((int)handle);
    int status = aether_memory_read((aether_handle_t)handle, 0, buffer, size);
    (void)aether_destroy_handle((aether_handle_t)handle);
    return status ? port_status(status) : (ssize_t)size;
}

char *getcwd(char *buffer, size_t size) {
    size_t length = strlen(cwd) + 1;
    if (!buffer && !size)
        size = length;
    if (size < length) {
        errno = ERANGE;
        return NULL;
    }
    if (!buffer)
        buffer = malloc(size);
    return buffer ? memcpy(buffer, cwd, length) : NULL;
}

int chdir(const char *path) {
    struct tree_info info;
    if (resolve(path, true, &info))
        return -1;
    if (!S_ISDIR(info.mode))
        return port_error(ENOTDIR);
    char *absolute = port_path(path);
    if (!absolute)
        return -1;
    char *cursor = absolute + 1;
    size_t used = 1;
    char *part;
    while ((part = strsep(&cursor, "/"))) {
        if (!part[0] || !strcmp(part, "."))
            continue;
        if (!strcmp(part, "..")) {
            while (used > 1 && absolute[used - 1] != '/')
                --used;
            if (used > 1)
                --used;
            continue;
        }
        size_t length = strlen(part);
        if (used > 1)
            absolute[used++] = '/';
        memmove(absolute + used, part, length);
        used += length;
    }
    absolute[used] = 0;
    free(cwd);
    cwd = absolute;
    return 0;
}

struct port_directory {
    uint64_t id, cursor;
    struct dirent *entry;
};
DIR *opendir(const char *path) {
    struct tree_info info;
    if (resolve(path, true, &info))
        return NULL;
    if (!S_ISDIR(info.mode)) {
        errno = ENOTDIR;
        return NULL;
    }
    DIR *dir = calloc(1, sizeof(*dir));
    if (dir)
        dir->id = info.id;
    else
        errno = ENOMEM;
    return dir;
}

struct dirent *readdir(DIR *dir) {
    char *name;
    struct tree_info info;
    int status = tree_child(port_tree(), dir->id, &dir->cursor, &name, &info);
    if (status) {
        if (status != AETHER_NOT_FOUND)
            port_status(status);
        return NULL;
    }
    size_t length = strlen(name) + 1;
    struct dirent *entry = realloc(dir->entry, sizeof(*entry) + length);
    if (!entry) {
        free(name);
        errno = ENOMEM;
        return NULL;
    }
    dir->entry = entry;
    entry->d_ino = info.id;
    entry->d_type = (unsigned char)((info.mode & S_IFMT) >> 12);
    memcpy(entry->d_name, name, length);
    free(name);
    return entry;
}

int closedir(DIR *dir) {
    free(dir->entry);
    free(dir);
    return 0;
}
