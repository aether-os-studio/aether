#include "port.h"
#include "pty-internal.h"
#include <aether/ring.h>

/* End-of-file is distinguishable from every input byte, including NUL. */
enum { END_LINE = 1 << 8 };

struct stream {
    struct pty_queue *queue;
    uint16_t *data;
    size_t capacity;
};

static struct stream stream(struct port_pty *pty, size_t length, bool output) {
    size_t capacity = (length - sizeof(*pty)) / (2 * sizeof(*pty->data));
    return (struct stream){output ? &pty->output : &pty->input,
                           pty->data + (output ? capacity : 0), capacity};
}

void port_pty_init(struct port_pty *pty, const struct termios *attrs,
                   const struct winsize *size) {
    ulock_init(&pty->lock);
    pty->attrs = attrs
                     ? *attrs
                     : (struct termios){.c_iflag = ICRNL,
                                        .c_oflag = OPOST | ONLCR,
                                        .c_cflag = CS8,
                                        .c_lflag = ECHO | ICANON | ISIG | ECHOK,
                                        .c_cc = {[VINTR] = 3,
                                                 [VEOF] = 4,
                                                 [VERASE] = 127,
                                                 [VKILL] = 21,
                                                 [VMIN] = 1}};
    if (size)
        pty->size = *size;
}

int port_pty_configure(struct port_pty *pty, int action,
                       const struct termios *attrs) {
    ulock_lock(&pty->lock);
    if (action == TCSAFLUSH) {
        pty->input = (struct pty_queue){0};
        atomic_store(&pty->events.interrupt, 0);
    } else if (!(attrs->c_lflag & ICANON))
        pty->input.ready = pty->input.length;
    pty->attrs = *attrs;
    ulock_unlock(&pty->lock);
    aether_ring_notify(&pty->changed);
    return 0;
}

static size_t available(struct stream s) {
    return s.capacity - s.queue->length;
}

static void push(struct stream s, uint16_t value, bool commit) {
    struct pty_queue *q = s.queue;
    s.data[(q->head + q->length) % s.capacity] = value;
    ++q->length;
    if (commit || q->length == s.capacity)
        q->ready = q->length;
}

static bool output_char(struct stream output, const struct termios *attrs,
                        unsigned char c) {
    bool crlf =
        c == '\n' && (attrs->c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR);
    if (available(output) < (crlf ? 2U : 1U))
        return false;
    if (crlf)
        push(output, '\r', true);
    push(output, c, true);
    return true;
}

static bool input_char(struct stream input, struct stream output,
                       struct port_pty *pty, unsigned char c) {
    const struct termios *attrs = &pty->attrs;
    struct pty_queue *q = input.queue;
    bool canonical = attrs->c_lflag & ICANON;
    bool echo = attrs->c_lflag & ECHO;
    if (attrs->c_iflag & ISTRIP)
        c &= 0x7f;
    if (c == '\r' && (attrs->c_iflag & ICRNL))
        c = '\n';
    else if (c == '\n' && (attrs->c_iflag & INLCR))
        c = '\r';
    if ((attrs->c_lflag & ISIG) && c && c == attrs->c_cc[VINTR]) {
        if (echo) {
            if (available(output) < 4)
                return false;
            push(output, '^', true);
            push(output, c ^ 0x40, true);
            output_char(output, attrs, '\n');
        }
        *q = (struct pty_queue){0};
        atomic_store(&pty->events.interrupt, 1);
        aether_futex_wake((const uint32_t *)&pty->events.interrupt, UINT32_MAX);
        return true;
    }
    if (canonical && c) {
        if (c == attrs->c_cc[VKILL]) {
            if (echo && (attrs->c_lflag & ECHOK) &&
                !output_char(output, attrs, '\n'))
                return false;
            q->length = q->ready;
            return true;
        }
        if (c == attrs->c_cc[VERASE] || c == '\b') {
            if (q->length == q->ready)
                return true;
            if (echo) {
                if (available(output) < 3)
                    return false;
                push(output, '\b', true);
                push(output, ' ', true);
                push(output, '\b', true);
            }
            do {
                --q->length;
            } while (q->length > q->ready &&
                     (input.data[(q->head + q->length) % input.capacity] &
                      0xc0) == 0x80);
            return true;
        }
        if (c == attrs->c_cc[VEOF]) {
            if (!available(input))
                return false;
            push(input, END_LINE, true);
            return true;
        }
    }
    if (!available(input))
        return false;
    if ((echo || (canonical && c == '\n' && (attrs->c_lflag & ECHONL))) &&
        !output_char(output, attrs, c))
        return false;
    push(input, c, !canonical || c == '\n' || (c && c == attrs->c_cc[VEOL]));
    return true;
}

static _Atomic uint32_t *peer(struct port_pty *pty, bool master) {
    return master ? &pty->slave_closed : &pty->master_closed;
}

void port_pty_arm(struct port_pty *pty, bool master, size_t length,
                  struct pollfd *fd, struct aether_futex_wait *words) {
    words[0] =
        (struct aether_futex_wait){.address = (uintptr_t)&pty->changed,
                                   .expected = aether_ring_arm(&pty->changed)};
    words[1] =
        (struct aether_futex_wait){.address = (uintptr_t)peer(pty, master)};
    ulock_lock(&pty->lock);
    if (master ? (pty->output.ready &&
                  (!pty->stopped || atomic_load(&pty->slave_closed)))
               : (pty->input.ready || atomic_load(&pty->events.interrupt)))
        fd->revents |= fd->events & POLLIN;
    if (atomic_load(peer(pty, master)))
        fd->revents |= POLLHUP;
    else if (available(stream(pty, length, !master)) &&
             (!master || !(pty->attrs.c_lflag & ECHO) ||
              available(stream(pty, length, true)) >= 3))
        fd->revents |= fd->events & POLLOUT;
    ulock_unlock(&pty->lock);
}

ssize_t port_pty_transfer(struct port_pty *pty, bool master, size_t length,
                          void *data, size_t bytes, bool writing, int flags) {
    struct stream output = stream(pty, length, true);
    struct stream input = stream(pty, length, false);
    struct stream source = master ? output : input;
    unsigned char *buf = data;
    for (;;) {
        struct aether_futex_wait words[] = {
            {.address = (uintptr_t)&pty->changed,
             .expected = aether_ring_arm(&pty->changed)},
            {.address = (uintptr_t)peer(pty, master)}};
        ulock_lock(&pty->lock);
        bool closed = atomic_load(peer(pty, master));
        size_t count = 0;
        bool end = false;
        if (writing && !closed) {
            while (count < bytes &&
                   (master ? input_char(input, output, pty, buf[count])
                           : output_char(output, &pty->attrs, buf[count])))
                ++count;
        } else if (!writing && !master && pty->resized) {
            pty->resized = false;
            ulock_unlock(&pty->lock);
            raise(SIGWINCH);
            continue;
        } else if (!writing && !master &&
                   atomic_exchange(&pty->events.interrupt, 0)) {
            ulock_unlock(&pty->lock);
            raise(SIGINT);
            return port_error(EINTR);
        } else if (!writing && (!master || !pty->stopped || closed)) {
            struct pty_queue *q = source.queue;
            while (q->ready && count < bytes) {
                uint16_t c = source.data[q->head];
                q->head = (q->head + 1) % source.capacity;
                --q->length;
                --q->ready;
                if (c == END_LINE) {
                    end = true;
                    break;
                }
                buf[count++] = c;
                if (!master && (pty->attrs.c_lflag & ICANON) &&
                    (c == '\n' || (c && c == pty->attrs.c_cc[VEOL])))
                    break;
            }
        }
        ulock_unlock(&pty->lock);
        if (count || end) {
            aether_ring_notify(&pty->changed);
            return count;
        }
        if (closed)
            return writing ? port_error(EIO) : 0;
        if (flags & O_NONBLOCK)
            return port_error(EAGAIN);
        int status =
            aether_futex_wait_many(words, sizeof(words) / sizeof(*words),
                                   port_deadline(AETHER_WAIT_FOREVER));
        if (port_timer_check())
            return -1;
        if (status && status != AETHER_BUSY && status != AETHER_TIMED_OUT)
            return port_status(status);
    }
}

pid_t forkpty(int *master, char *name, const struct termios *attrs,
              const struct winsize *size) {
    int slave;
    if (openpty(master, &slave, name, attrs, size))
        return -1;
    pid_t pid = fork();
    if (!pid) {
        close(*master);
        for (int fd = 0; fd <= 2; ++fd)
            if (dup2(slave, fd) < 0)
                _exit(127);
        if (slave > 2)
            close(slave);
        return 0;
    }
    close(slave);
    if (pid < 0)
        close(*master);
    return pid;
}
