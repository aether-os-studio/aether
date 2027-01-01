#include "net.h"
#include "ngx_aether.h"
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/format.h>
#include <aether/hashmap.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/tree.h>
#include <aether/umalloc.h>
#include <nginx.h>

#define HEADER_LIMIT 8192U
#define CONNECTION_LIMIT 256U
#define WINDOW_SIZE (AETHER_NET_TRANSFER_MAX + CONNECTION_LIMIT * HEADER_LIMIT)
#define KEEPALIVE_REQUESTS 1000U
#define NS_PER_SECOND UINT64_C(1000000000)
#define REQUEST_TIMEOUT (15 * NS_PER_SECOND)

enum response_id { ROOT, HEALTH, BAD, MISSING, METHOD, LARGE, RESPONSES };

struct response {
    uint32_t offset, header, total;
};

struct connection {
    struct connection *next;
    uint64_t socket, deadline, submitted;
    uint32_t ready, used, consumed, sent, end, offset, requests;
    uint32_t pending;
    ngx_http_request_t request;
    bool line, host, content_length, close, keepalive, sending;
    bool queued, closing;
};

static struct native_net net;
static struct uhashmap sockets;
static struct connection *connections, *free_connections, *first, *last;
static struct response responses[RESPONSES][2];
static uint64_t listener;
static bool accepts;

static uint32_t header_offset(const struct connection *c) {
    return AETHER_NET_TRANSFER_MAX + (uint32_t)(c - connections) * HEADER_LIMIT;
}

static uint64_t now(void) {
    return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
}

static bool equal(const void *text, size_t size, const char *literal) {
    return size == strlen(literal) && memcmp(text, literal, size) == 0;
}

static bool word(const u_char *a, size_t size, const char *b) {
    if (size != strlen(b))
        return false;
    for (size_t i = 0; i < size; ++i) {
        unsigned c = a[i];
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (c != (unsigned char)b[i])
            return false;
    }
    return true;
}

static void connection_tokens(struct connection *c, const u_char *p,
                              const u_char *end) {
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == ','))
            ++p;
        const u_char *start = p;
        while (p < end && *p != ',')
            ++p;
        const u_char *stop = p;
        while (stop > start && (stop[-1] == ' ' || stop[-1] == '\t'))
            --stop;
        c->close |= word(start, (size_t)(stop - start), "close");
        c->keepalive |= word(start, (size_t)(stop - start), "keep-alive");
    }
}

static bool header(struct connection *c) {
    ngx_http_request_t *r = &c->request;
    const u_char *name = r->header_name_start;
    const u_char *value = r->header_start, *end = r->header_end;
    size_t length = (size_t)(r->header_name_end - name);
    if (r->invalid_header || name[length] != ':')
        return false;
    while (value < end && (*value == ' ' || *value == '\t'))
        ++value;
    while (end > value && (end[-1] == ' ' || end[-1] == '\t'))
        --end;
    for (const u_char *p = value; p < end; ++p)
        if ((*p < 32 && *p != '\t') || *p == 127)
            return false;
    if (word(name, length, "host")) {
        if (c->host || value == end)
            return false;
        for (const u_char *p = value; p < end; ++p)
            if (*p <= ' ' || *p == '/' || *p == '\\' || *p == ',')
                return false;
        c->host = true;
    } else if (word(name, length, "content-length")) {
        if (c->content_length || value == end)
            return false;
        c->content_length = true;
        for (; value < end; ++value)
            if (*value != '0')
                return false;
    } else if (word(name, length, "transfer-encoding") ||
               word(name, length, "expect")) {
        return false;
    } else if (word(name, length, "connection")) {
        connection_tokens(c, value, end);
    }
    return true;
}

static enum response_id parse(struct connection *c) {
    ngx_http_request_t *r = &c->request;
    u_char *header_bytes = net.bytes + header_offset(c);
    ngx_buf_t buf = {.pos = header_bytes + c->consumed,
                     .last = header_bytes + c->used};
    if (!c->line) {
        ngx_int_t rc = ngx_http_parse_request_line(r, &buf);
        c->consumed = (uint32_t)(buf.pos - header_bytes);
        if (rc == NGX_AGAIN)
            return c->used == HEADER_LIMIT ? LARGE : RESPONSES;
        if (rc != NGX_OK ||
            (r->http_version != NGX_HTTP_VERSION_10 &&
             r->http_version != NGX_HTTP_VERSION_11) ||
            r->schema_start || !r->uri_start || *r->uri_start != '/')
            return BAD;
        c->line = true;
    }
    for (;;) {
        ngx_int_t rc = ngx_http_parse_header_line(r, &buf, 0);
        c->consumed = (uint32_t)(buf.pos - header_bytes);
        if (rc == NGX_AGAIN)
            return c->used == HEADER_LIMIT ? LARGE : RESPONSES;
        if (rc == NGX_HTTP_PARSE_HEADER_DONE)
            break;
        if (rc != NGX_OK || !header(c))
            return BAD;
    }
    if (!c->host && r->http_version == NGX_HTTP_VERSION_11)
        return BAD;
    if (r->method != NGX_HTTP_GET && r->method != NGX_HTTP_HEAD)
        return METHOD;
    const u_char *end = r->args_start ? r->args_start - 1 : r->uri_end;
    size_t length = (size_t)(end - r->uri_start);
    if (equal(r->uri_start, length, "/"))
        return ROOT;
    if (equal(r->uri_start, length, "/healthz"))
        return HEALTH;
    return MISSING;
}

static int make_responses(const void *body, size_t size) {
    static const struct {
        const char *status, *body;
    } templates[RESPONSES] = {
        [ROOT] = {"200 OK", NULL},
        [HEALTH] = {"200 OK", "ok\n"},
        [BAD] = {"400 Bad Request", "Bad request\n"},
        [MISSING] = {"404 Not Found", "Not found\n"},
        [METHOD] = {"405 Method Not Allowed", "Method not allowed\n"},
        [LARGE] = {"431 Request Header Fields Too Large",
                   "Header too large\n"}};
    /* Two variants per route. Both root variants contain their own body
     * so the usual response leaves netserver in a single SEND request. */
    uint32_t offset = 0;
    for (enum response_id id = ROOT; id < RESPONSES; ++id) {
        for (unsigned keep = 0; keep < 2; ++keep) {
            const void *data = id == ROOT ? body : templates[id].body;
            size_t length = id == ROOT ? size : strlen(templates[id].body);
            size_t left = AETHER_NET_TRANSFER_MAX - offset;
            int bytes = usnprintf(
                (char *)net.bytes + offset, left,
                "HTTP/1.1 %s\r\nServer: " NGINX_VER "\r\n"
                "Content-Type: text/plain\r\nContent-Length: %zu\r\n"
                "Connection: %s\r\n%s\r\n",
                templates[id].status, length, keep ? "keep-alive" : "close",
                id == METHOD ? "Allow: GET, HEAD\r\n" : "");
            if (bytes < 0 || (size_t)bytes >= left ||
                length > left - (size_t)bytes)
                return AETHER_NO_SPACE;
            memcpy(net.bytes + offset + (unsigned)bytes, data, length);
            responses[id][keep] = (struct response){
                .offset = offset,
                .header = (uint32_t)bytes,
                .total = (uint32_t)((unsigned)bytes + length)};
            offset += responses[id][keep].total;
        }
    }
    return AETHER_OK;
}

static int setup_responses(aether_handle_t bus, const char *path) {
    static const char default_body[] = "nginx on Aether\n";
    if (!path)
        return make_responses(default_body, sizeof(default_body) - 1);
    struct device_session tree;
    int rc = tree_connect(&tree, bus, "fs/root", 0);
    if (rc)
        return rc;
    struct tree_info info;
    rc = tree_lookup(&tree, path, true, &info);
    if (!rc && (info.mode & TREE_KIND) != TREE_REGULAR)
        rc = AETHER_WRONG_TYPE;
    int64_t file = rc ? rc : tree_snapshot(&tree, info.id, &info);
    if (file >= 0) {
        if (info.size > 24 * 1024) {
            rc = AETHER_LIMIT;
        } else if (info.size) {
            size_t mapped = ((size_t)info.size + AETHER_PAGE_SIZE - 1) &
                            ~(size_t)(AETHER_PAGE_SIZE - 1);
            int64_t addr = aether_map_any(0, (aether_handle_t)file, 0, mapped,
                                          AETHER_PROT_READ);
            if (addr < 0)
                rc = (int)addr;
            else {
                rc = make_responses((const void *)(uintptr_t)addr,
                                    (size_t)info.size);
                (void)aether_unmap(0, (uintptr_t)addr, mapped);
            }
        } else {
            rc = make_responses("", 0);
        }
        (void)aether_destroy_handle((aether_handle_t)file);
    } else {
        rc = (int)file;
    }
    device_disconnect(&tree);
    return rc;
}

static void schedule(struct connection *c) {
    if (c->queued || c->pending)
        return;
    uint32_t interest = c->sending ? AETHER_NET_WRITABLE : AETHER_NET_READABLE;
    if (!c->closing && !(c->ready & (interest | AETHER_NET_ERROR)) &&
        (c->sending || c->used == c->consumed))
        return;
    c->queued = true;
    c->next = NULL;
    if (last)
        last->next = c;
    else
        first = c;
    last = c;
}

static void net_event(const struct aether_net_control *event) {
    if (event->socket == listener) {
        accepts |= (event->flags & AETHER_NET_READABLE) != 0;
        if (event->flags & AETHER_NET_ERROR)
            net.failure = event->status ? event->status : AETHER_FAULT;
        return;
    }
    struct connection *c = uhashmap_get(&sockets, event->socket);
    if (c) {
        c->ready |= event->flags;
        schedule(c);
    }
}

static void close_socket(uint64_t socket) {
    struct aether_net_control control = {.operation = AETHER_NET_CLOSE,
                                         .socket = socket};
    (void)native_net_call(&net, &control, 0, 0, 0);
}

static int accept_connections(void) {
    for (unsigned i = 0; i < 16 && accepts; ++i) {
        accepts = false;
        struct aether_net_control ctl = {.operation = AETHER_NET_ACCEPT,
                                         .socket = listener};
        int rc = native_net_call(&net, &ctl, 0, 0, 0);
        if (rc == AETHER_BUSY)
            return AETHER_OK;
        if (rc)
            return rc;
        accepts = true;
        if (!free_connections) {
            close_socket(ctl.socket);
            continue;
        }
        struct connection *c = free_connections;
        free_connections = c->next;
        *c = (struct connection){0};
        c->socket = ctl.socket;
        c->ready = ctl.flags;
        c->deadline = now() + REQUEST_TIMEOUT;
        if (!uhashmap_put(&sockets, c->socket, c))
            return AETHER_NO_MEMORY;
        schedule(c);
    }
    return AETHER_OK;
}

static void submit(struct connection *c, uint32_t operation, uint32_t offset,
                   uint32_t length) {
    struct aether_net_control ctl = {.operation = operation,
                                     .socket = c->socket,
                                     .flags = AETHER_NET_SHARED,
                                     .length = length,
                                     .value = offset};
    int rc = native_net_submit(&net, &ctl);
    if (!rc) {
        c->pending = operation;
        c->submitted = now();
        c->ready &= ~(operation == AETHER_NET_SEND ? AETHER_NET_WRITABLE
                                                   : AETHER_NET_READABLE);
    } else if (rc != AETHER_BUSY) {
        net.failure = rc;
    }
}

static void sent_response(struct connection *c) {
    if (c->close) {
        c->closing = true;
        return;
    }
    c->used -= c->consumed;
    if (c->used) {
        u_char *header_bytes = net.bytes + header_offset(c);
        memmove(header_bytes, header_bytes + c->consumed, c->used);
    }
    c->consumed = c->sent = 0;
    c->request = (ngx_http_request_t){0};
    c->line = c->host = c->content_length = c->keepalive = c->sending = false;
    c->deadline = now() + REQUEST_TIMEOUT;
}

static void complete_transfer(const struct aether_net_control *ctl) {
    struct connection *c = uhashmap_get(&sockets, ctl->socket);
    if (!c || !c->pending || c->pending != ctl->operation)
        return;
    c->pending = 0;
    bool sending = ctl->operation == AETHER_NET_SEND;
    uint32_t size = sending ? c->end - c->sent : HEADER_LIMIT - c->used;
    uint32_t ready = ctl->flags >> AETHER_NET_STATE_SHIFT;
    if (ctl->status == AETHER_BUSY)
        ready &= ~(sending ? AETHER_NET_WRITABLE : AETHER_NET_READABLE);
    if (ctl->flags & AETHER_NET_REPLY_STATE)
        c->ready |= ready;
    if (ctl->status == AETHER_BUSY) {
        schedule(c);
        return;
    }
    if (ctl->status || !ctl->length || ctl->length > size) {
        c->closing = true;
    } else if (sending) {
        c->sent += ctl->length;
        if (c->sent == c->end)
            sent_response(c);
    } else {
        c->used += ctl->length;
    }
    schedule(c);
}

static bool advance(struct connection *c) {
    if (c->closing || (c->ready & AETHER_NET_ERROR))
        return false;
    if (!c->sending) {
        enum response_id result = parse(c);
        if (result == RESPONSES) {
            if (c->ready & AETHER_NET_READABLE)
                submit(c, AETHER_NET_RECEIVE, header_offset(c) + c->used,
                       HEADER_LIMIT - c->used);
            return true;
        }
        ++c->requests;
        c->close |=
            result == BAD || result == LARGE || result == METHOD ||
            c->requests >= KEEPALIVE_REQUESTS ||
            (c->request.http_version == NGX_HTTP_VERSION_10 && !c->keepalive);
        const struct response *response = &responses[result][!c->close];
        c->offset = response->offset;
        c->end = c->request.method == NGX_HTTP_HEAD ? response->header
                                                    : response->total;
        c->sending = true;
    }
    if (c->ready & AETHER_NET_WRITABLE)
        submit(c, AETHER_NET_SEND, c->offset + c->sent, c->end - c->sent);
    return true;
}

static int listen_on(uint16_t port) {
    const uint16_t one = 1;
    uint16_t network_port =
        *(const uint8_t *)&one ? __builtin_bswap16(port) : port;
    struct aether_net_control ctl = {.operation = AETHER_NET_CREATE,
                                     .value = AETHER_NET_TCP,
                                     .address.family = 2};
    int rc = native_net_call(&net, &ctl, 0, 0, 0);
    if (rc)
        return rc;
    listener = ctl.socket;
    ctl = (struct aether_net_control){
        .operation = AETHER_NET_BIND,
        .socket = listener,
        .address = {.family = 2, .port = network_port}};
    rc = native_net_call(&net, &ctl, 0, 0, 0);
    if (rc)
        return rc;
    ctl = (struct aether_net_control){
        .operation = AETHER_NET_LISTEN, .socket = listener, .value = 255};
    return native_net_call(&net, &ctl, 0, 0, 0);
}

static int serve(void) {
    uint64_t scan = now() + NS_PER_SECOND;
    accepts = true;
    while (!net.failure) {
        int rc = native_net_events(&net, accepts || first ? 0 : scan);
        if (rc)
            return rc;
        rc = accept_connections();
        if (rc)
            return rc;
        for (unsigned i = 0; first && i < 32; ++i) {
            struct connection *c = first;
            first = c->next;
            if (!first)
                last = NULL;
            c->queued = false;
            if (advance(c)) {
                schedule(c);
            } else {
                uint64_t socket = c->socket;
                (void)uhashmap_remove(&sockets, socket);
                c->socket = 0;
                c->next = free_connections;
                free_connections = c;
                close_socket(socket);
            }
        }
        uint64_t time = now();
        if (time >= scan) {
            int status = aether_channel_status(net.channel);
            if (status)
                return status;
            for (unsigned i = 0; i < CONNECTION_LIMIT; ++i) {
                struct connection *c = connections + i;
                if (c->pending && time - c->submitted >= DEVICE_TIMEOUT_NS)
                    return AETHER_TIMED_OUT;
                if (c->socket && time >= c->deadline) {
                    c->closing = true;
                    schedule(c);
                }
            }
            scan = time + NS_PER_SECOND;
        }
    }
    return net.failure;
}

int aether_main(const struct aether_bootstrap *boot) {
    const char *const *args = (const void *)(uintptr_t)boot->argv;
    unsigned port = 8080;
    if (boot->argument_count > 3)
        return AETHER_INVALID;
    if (boot->argument_count >= 2) {
        port = 0;
        for (const char *p = args[1]; *p; ++p) {
            if (*p < '0' || *p > '9' || port > 6553)
                return AETHER_INVALID;
            port = port * 10 + (unsigned)(*p - '0');
        }
        if (!port || port > UINT16_MAX)
            return AETHER_INVALID;
    }
    connections = ucalloc(CONNECTION_LIMIT, sizeof(*connections));
    if (!connections || !uhashmap_reserve(&sockets, CONNECTION_LIMIT))
        return AETHER_NO_MEMORY;
    for (unsigned i = CONNECTION_LIMIT; i != 0; --i) {
        connections[i - 1].next = free_connections;
        free_connections = connections + i - 1;
    }
    net.event = net_event;
    net.complete = complete_transfer;
    int rc = native_net_open(&net, boot->endpoint, WINDOW_SIZE);
    if (!rc)
        rc = setup_responses(boot->endpoint,
                             boot->argument_count == 3 ? args[2] : NULL);
    if (!rc)
        rc = listen_on((uint16_t)port);
    if (!rc) {
        char name[AMBUS_NAME_SIZE];
        usnprintf(name, sizeof(name), "session/nginx/%u", port);
        rc = ambus_register(boot->endpoint, net.reply.channel, name, 0);
    }
    if (!rc) {
        char message[96];
        int size = usnprintf(message, sizeof(message),
                             NGINX_VER " listening on TCP port %u", port);
        (void)aether_log_print(AETHER_LOG_INFO, message, (size_t)size);
        rc = serve();
    }
    native_net_close(&net);
    uhashmap_destroy(&sockets);
    ufree(connections);
    return rc;
}
