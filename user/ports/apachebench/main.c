#include "ab_aether.h"
#include "net.h"
#include <aether/boot.h>
#include <aether/format.h>
#include <aether/hashmap.h>
#include <aether/output.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

#define MAX_CONNECTIONS 256U
#define MAX_REQUESTS 10000000U
#define BUFFER_SIZE 8192U
#define NS_PER_SECOND UINT64_C(1000000000)

enum phase { IDLE, CONNECT, SEND, RECEIVE, CLOSE };

struct connection {
    uint64_t socket, start;
    uint32_t ready, pending, sent, used, scan;
    uint64_t body, expected;
    enum phase phase;
    bool headers, has_length, keep, success;
    unsigned code;
};

static struct native_net net;
static struct uhashmap sockets;
static struct connection *slots;
static struct aether_net_address destination = {.family = 2};
static uint64_t *samples;
static uint32_t request_size;
static unsigned requests = 1, concurrency = 1, timeout = 30;
static unsigned started, completed, failures, non_2xx, reused;
static uint64_t received, document_length;
static bool keepalive, head, variable, percentiles = true, have_length;
static struct aether_output output, diagnostics;
static int output_status;

void ab_print(const char *format, ...) {
    char line[AETHER_LOG_LIMIT];
    va_list args;
    va_start(args, format);
    int size = uvsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (!output_status && size > 0 && (size_t)size < sizeof(line))
        output_status = aether_output_write(&output, line, (size_t)size);
}

static uint64_t now(void) {
    return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
}

static bool equal(const char *a, size_t size, const char *b) {
    if (size != strlen(b))
        return false;
    for (size_t i = 0; i < size; ++i) {
        unsigned char c = (unsigned char)a[i];
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (c != (unsigned char)b[i])
            return false;
    }
    return true;
}

static bool decimal(const char *text, size_t size, uint64_t max,
                    uint64_t *out) {
    if (!size)
        return false;
    uint64_t value = 0;
    for (size_t i = 0; i < size; ++i) {
        if (text[i] < '0' || text[i] > '9')
            return false;
        unsigned digit = (unsigned)(text[i] - '0');
        if (value > max / 10 || (value == max / 10 && digit > max % 10))
            return false;
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

static bool endpoint(const char *url, const char **path, const char **host,
                     size_t *host_length) {
    if (strlen(url) > 7 && memcmp(url, "http://", 7) == 0)
        url += 7;
    *host = url;
    const char *name = url;
    while (*url && *url != ':' && *url != '/')
        ++url;
    if (equal(name, (size_t)(url - name), "localhost")) {
        destination.bytes[0] = 127;
        destination.bytes[3] = 1;
    } else {
        const char *end = url;
        for (unsigned i = 0; i < 4; ++i) {
            const char *part = name;
            while (name < end && *name != '.')
                ++name;
            uint64_t number;
            if (!decimal(part, (size_t)(name - part), 255, &number) ||
                ((i == 3) != (name == end)))
                return false;
            destination.bytes[i] = (uint8_t)number;
            if (name < end)
                ++name;
        }
    }
    uint64_t port = 80;
    if (*url == ':') {
        const char *text = ++url;
        while (*url && *url != '/')
            ++url;
        if (!decimal(text, (size_t)(url - text), UINT16_MAX, &port) || !port)
            return false;
    }
    uint8_t bytes[] = {(uint8_t)(port >> 8), (uint8_t)port};
    memcpy(&destination.port, bytes, sizeof(bytes));
    *host_length = (size_t)(url - *host);
    *path = url;
    if (*url != '/')
        return false;
    for (; *url; ++url)
        if ((unsigned char)*url <= ' ' || (unsigned char)*url == 127)
            return false;
    return true;
}

static uint32_t buffer_offset(const struct connection *c) {
    return (1U + (uint32_t)(c - slots)) * BUFFER_SIZE;
}

static void net_event(const struct aether_net_control *ctl) {
    struct connection *c = uhashmap_get(&sockets, ctl->socket);
    if (!c)
        return;
    c->ready |= ctl->flags;
    if (c->phase == CONNECT && ctl->value == 1)
        c->phase = SEND;
}

static void start_socket(struct connection *c) {
    *c = (struct connection){.start = now(), .phase = CONNECT};
    ++started;
    struct aether_net_control ctl = {.operation = AETHER_NET_CREATE,
                                     .value = AETHER_NET_TCP,
                                     .address.family = 2};
    int rc = native_net_call(&net, &ctl, 0, 0, 0);
    if (rc) {
        c->phase = CLOSE;
        return;
    }
    c->socket = ctl.socket;
    if (!uhashmap_put(&sockets, c->socket, c)) {
        net.failure = AETHER_NO_MEMORY;
        return;
    }
    ctl = (struct aether_net_control){.operation = AETHER_NET_CONNECT,
                                      .socket = c->socket,
                                      .address = destination};
    rc = native_net_call(&net, &ctl, 0, 0, 0);
    if (rc == AETHER_OK) {
        c->phase = SEND;
        c->ready |= AETHER_NET_WRITABLE;
    } else if (rc != AETHER_BUSY) {
        c->phase = CLOSE;
    }
}

static bool parse_headers(struct connection *c, const char *buf,
                          uint32_t header_length) {
    if (header_length < 16 || memcmp(buf, "HTTP/1.", 7) || buf[8] != ' ' ||
        (buf[7] != '0' && buf[7] != '1'))
        return false;
    uint64_t code;
    if (!decimal(buf + 9, 3, 599, &code) || code < 200 ||
        (buf[12] != ' ' && buf[12] != '\r'))
        return false;
    c->code = (unsigned)code;
    bool close = false, persistent = buf[7] == '1';
    uint32_t start = 12;
    for (uint32_t i = 12; i + 1 < header_length; ++i) {
        if (buf[i] != '\r' || buf[i + 1] != '\n')
            continue;
        if (start != 12 && start < i) {
            uint32_t colon = start;
            while (colon < i && buf[colon] != ':')
                ++colon;
            if (colon == i)
                return false;
            const char *name = buf + start;
            uint32_t name_length = colon - start;
            uint32_t value = colon + 1, end = i;
            while (value < end && (buf[value] == ' ' || buf[value] == '\t'))
                ++value;
            while (end > value && (buf[end - 1] == ' ' || buf[end - 1] == '\t'))
                --end;
            if (equal(name, name_length, "content-length")) {
                if (c->has_length || !decimal(buf + value, end - value,
                                              UINT64_MAX, &c->expected))
                    return false;
                c->has_length = true;
            } else if (equal(name, name_length, "transfer-encoding")) {
                return false;
            } else if (equal(name, name_length, "connection")) {
                close |= equal(buf + value, end - value, "close");
                persistent |= equal(buf + value, end - value, "keep-alive");
            }
        }
        start = i + 2;
        ++i;
    }
    if (head || code == 204 || code == 304) {
        c->has_length = true;
        c->expected = 0;
    }
    c->keep = keepalive && persistent && !close && c->has_length;
    c->headers = true;
    c->body = c->used - header_length;
    return !c->has_length || c->body <= c->expected;
}

static void receive_response(struct connection *c, uint32_t bytes) {
    if (!bytes) {
        c->success = c->headers && !c->has_length;
        c->keep = false;
        c->phase = CLOSE;
        return;
    }
    received += bytes;
    if (c->headers) {
        if (c->has_length && bytes > c->expected - c->body) {
            c->phase = CLOSE;
            return;
        }
        c->body += bytes;
    } else {
        c->used += bytes;
        const char *buf = (const void *)(net.bytes + buffer_offset(c));
        while (c->scan + 4 <= c->used && memcmp(buf + c->scan, "\r\n\r\n", 4))
            ++c->scan;
        if (c->scan + 4 > c->used) {
            if (c->used == BUFFER_SIZE)
                c->phase = CLOSE;
            return;
        }
        if (!parse_headers(c, buf, c->scan + 4)) {
            c->phase = CLOSE;
            return;
        }
    }
    if (c->has_length && c->body == c->expected) {
        c->success = true;
        c->phase = CLOSE;
    }
}

static void complete_transfer(const struct aether_net_control *ctl) {
    struct connection *c = uhashmap_get(&sockets, ctl->socket);
    if (!c || !c->pending || c->pending != ctl->operation)
        return;
    c->pending = 0;
    bool sending = ctl->operation == AETHER_NET_SEND;
    uint32_t ready = ctl->flags >> AETHER_NET_STATE_SHIFT;
    if (ctl->status == AETHER_BUSY)
        ready &= ~(sending ? AETHER_NET_WRITABLE : AETHER_NET_READABLE);
    if (ctl->flags & AETHER_NET_REPLY_STATE)
        c->ready |= ready;
    if (ctl->status == AETHER_BUSY)
        return;
    if (ctl->status) {
        c->phase = CLOSE;
    } else if (sending) {
        if (!ctl->length || ctl->length > request_size - c->sent) {
            c->phase = CLOSE;
        } else {
            c->sent += ctl->length;
            if (c->sent == request_size)
                c->phase = RECEIVE;
        }
    } else if (ctl->length > BUFFER_SIZE - (c->headers ? 0 : c->used)) {
        c->phase = CLOSE;
    } else {
        receive_response(c, ctl->length);
    }
}

static bool step(struct connection *c) {
    if (c->phase == IDLE) {
        if (started == requests)
            return false;
        start_socket(c);
        return true;
    }
    if (now() - c->start >= timeout * NS_PER_SECOND) {
        if (c->pending) {
            net.failure = AETHER_TIMED_OUT;
            return false;
        }
        c->phase = CLOSE;
    }
    if (c->pending)
        return false;
    if (c->ready & AETHER_NET_ERROR)
        c->phase = CLOSE;
    if (c->phase == CLOSE) {
        samples[completed++] = (now() - c->start) / 1000;
        if (c->success) {
            non_2xx += c->code < 200 || c->code >= 300;
            if (!have_length) {
                document_length = c->body;
                have_length = true;
            }
            if (!variable && c->body != document_length)
                ++failures;
            if (c->keep && started < requests &&
                !(c->ready & AETHER_NET_HANGUP)) {
                uint64_t socket = c->socket;
                uint32_t ready = c->ready;
                *c = (struct connection){.socket = socket,
                                         .ready = ready,
                                         .phase = SEND,
                                         .start = now()};
                ++started;
                ++reused;
                return true;
            }
        } else {
            ++failures;
        }
        if (c->socket) {
            (void)uhashmap_remove(&sockets, c->socket);
            struct aether_net_control ctl = {.operation = AETHER_NET_CLOSE,
                                             .socket = c->socket};
            (void)native_net_call(&net, &ctl, 0, 0, 0);
        }
        c->phase = IDLE;
        return true;
    }
    bool sending = c->phase == SEND;
    if (c->phase == CONNECT ||
        !(c->ready & (sending ? AETHER_NET_WRITABLE : AETHER_NET_READABLE)))
        return false;
    uint32_t have = c->headers ? 0 : c->used;
    struct aether_net_control ctl = {
        .socket = c->socket,
        .operation = sending ? AETHER_NET_SEND : AETHER_NET_RECEIVE,
        .flags = AETHER_NET_SHARED,
        .value = sending ? c->sent : buffer_offset(c) + have,
        .length = sending ? request_size - c->sent : BUFFER_SIZE - have};
    int rc = native_net_submit(&net, &ctl);
    if (rc == AETHER_BUSY)
        return true;
    if (rc) {
        net.failure = rc;
        return false;
    }
    c->pending = ctl.operation;
    c->ready &= ~(sending ? AETHER_NET_WRITABLE : AETHER_NET_READABLE);
    return true;
}

static void sift(unsigned root, unsigned count) {
    uint64_t value = samples[root];
    for (unsigned child = root * 2 + 1; child < count; child = root * 2 + 1) {
        if (child + 1 < count && samples[child] < samples[child + 1])
            ++child;
        if (samples[child] <= value)
            break;
        samples[root] = samples[child];
        root = child;
    }
    samples[root] = value;
}

static uint64_t sample(unsigned index) { return samples[index]; }

static void report(uint64_t elapsed) {
    ab_print(
        "Concurrency Level:      %u\nTime taken for tests:   %.3f seconds\n"
        "Complete requests:      %u\nFailed requests:        %u\n"
        "Non-2xx responses:      %u\nKeep-Alive requests:    %u\n"
        "Total transferred:      %llu bytes\n",
        concurrency, (double)elapsed / NS_PER_SECOND, completed, failures,
        non_2xx, reused, (unsigned long long)received);
    if (completed && elapsed)
        ab_print_rates(completed, concurrency, (double)elapsed / NS_PER_SECOND,
                       received);
    if (percentiles && completed > 1) {
        for (unsigned i = completed / 2; i; --i)
            sift(i - 1, completed);
        for (unsigned i = completed - 1; i; --i) {
            uint64_t max = samples[0];
            samples[0] = samples[i];
            samples[i] = max;
            sift(0, i);
        }
        ab_print_percentiles(completed, sample);
    }
}

static void usage(struct aether_output *out) {
    static const char text[] =
        "Usage: ab [-n requests] [-c concurrency] [-s timeout] "
        "[-kidlq] http://IPv4[:port]/path\n";
    (void)aether_output_write(out, text, sizeof(text) - 1);
}

static int run(const struct aether_bootstrap *boot) {
    const char *const *args = (const void *)(uintptr_t)boot->argv;
    ab_print("This is ApacheBench, Version %s (Aether)\n", ab_version);
    unsigned i = 1;
    for (; i < boot->argument_count && args[i][0] == '-'; ++i) {
        const char *opt = args[i];
        if (strlen(opt) != 2)
            goto invalid;
        switch (opt[1]) {
        case 'V':
            return AETHER_OK;
        case 'h':
            usage(&output);
            return AETHER_OK;
        case 'k':
            keepalive = true;
            break;
        case 'i':
            head = true;
            break;
        case 'd':
            percentiles = false;
            break;
        case 'l':
            variable = true;
            break;
        case 'q':
            break;
        case 'n':
        case 'c':
        case 's': {
            uint64_t number;
            if (++i == boot->argument_count ||
                !decimal(args[i], strlen(args[i]), MAX_REQUESTS, &number) ||
                !number)
                goto invalid;
            if (opt[1] == 'n')
                requests = (unsigned)number;
            else if (opt[1] == 'c')
                concurrency = (unsigned)number;
            else
                timeout = (unsigned)number;
            break;
        }
        default:
            goto invalid;
        }
    }
    const char *path, *host;
    size_t host_length;
    if (i + 1 != boot->argument_count || concurrency > requests ||
        concurrency > MAX_CONNECTIONS || timeout > 3600 ||
        !endpoint(args[i], &path, &host, &host_length))
        goto invalid;

    slots = ucalloc(concurrency, sizeof(*slots));
    samples = ucalloc(requests, sizeof(*samples));
    if (!slots || !samples || !uhashmap_reserve(&sockets, concurrency))
        return AETHER_NO_MEMORY;
    net.event = net_event;
    net.complete = complete_transfer;
    int rc =
        native_net_open(&net, boot->endpoint, (concurrency + 1) * BUFFER_SIZE);
    if (rc)
        goto finish;
    int bytes = usnprintf((char *)net.bytes, BUFFER_SIZE,
                          "%s %s HTTP/1.0\r\nHost: %.*s\r\n"
                          "User-Agent: ApacheBench/%s\r\nAccept: */*\r\n"
                          "Connection: %s\r\n\r\n",
                          head ? "HEAD" : "GET", path, (int)host_length, host,
                          ab_version, keepalive ? "Keep-Alive" : "close");
    if (bytes <= 0 || bytes >= (int)BUFFER_SIZE) {
        rc = AETHER_LIMIT;
        goto finish;
    }
    request_size = (uint32_t)bytes;
    uint64_t start = now(), deadline = 0;
    while (completed < requests && !net.failure) {
        rc = native_net_events(&net, deadline);
        if (rc)
            break;
        bool work = false;
        for (unsigned slot = 0; slot < concurrency && !net.failure; ++slot)
            work |= step(slots + slot);
        deadline = work ? 0 : now() + NS_PER_SECOND;
    }
    report(now() - start);
    if (net.failure)
        rc = net.failure;
    else if (!rc && (failures || non_2xx))
        rc = AETHER_FAULT;
finish:
    if (rc) {
        char line[64];
        int length =
            usnprintf(line, sizeof(line), "ApacheBench: status %d\n", rc);
        if (length > 0 && (size_t)length < sizeof(line))
            (void)aether_output_write(&diagnostics, line, (size_t)length);
    }
    native_net_close(&net);
    uhashmap_destroy(&sockets);
    ufree(samples);
    ufree(slots);
    return rc;
invalid:
    usage(&diagnostics);
    return AETHER_INVALID;
}

int aether_main(const struct aether_bootstrap *boot) {
    int rc = aether_output_open(&output, boot, AETHER_OUTPUT_NORMAL);
    if (rc)
        return rc;
    rc = aether_output_open(&diagnostics, boot, AETHER_OUTPUT_ERROR);
    if (!rc) {
        rc = run(boot);
        aether_output_close(&diagnostics);
    }
    aether_output_close(&output);
    return rc ? rc : output_status;
}
