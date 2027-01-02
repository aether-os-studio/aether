#include <aether/ambus.h>
#include <aether/ddi.h>
#include <aether/format.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/usb-service.h>

struct usb_service {
    struct usb_service *next;
    struct usb_host *host;
    struct usb_bus_device *device;
    aether_handle_t endpoint;
    uint64_t tag;
    uint8_t reported;
    bool registered;
};

struct usb_reply {
    struct usb_reply *next;
    struct usb_control control;
    aether_handle_t capability;
    uint32_t rights;
    uint64_t cookie;
    int64_t deadline;
};

/* One transfer per endpoint: the host controller keeps a single one each. */
struct usb_slot {
    struct usb_session *session;
    struct usb_transfer transfer;
    uint64_t cookie;
    bool inflight;
};

struct usb_session {
    struct usb_session *next;
    struct usb_service *service;
    aether_handle_t endpoint, reply;
    uint64_t tag, id;
    struct usb_dma buffer;
    size_t request_count;
    struct usb_reply *responses, **tail;
    bool closing;
    unsigned int inflight, response_count;
    int64_t probe_at;
    struct usb_slot requests[];
};

static int respond(struct usb_session *session, struct usb_control control,
                   uint64_t cookie, aether_handle_t capability,
                   uint32_t rights) {
    control.version = USB_PROTOCOL_VERSION;
    control.device = session->id;
    if (session->responses == NULL && !session->closing) {
        int result =
            usb_send(session->reply, &control, capability, rights, cookie);
        if (result != AETHER_BUSY) {
            if (result != AETHER_OK)
                session->closing = true;
            return result;
        }
    }
    struct usb_reply *reply =
        session->response_count <
                session->request_count + AETHER_QUEUE_FAST_CAPACITY
            ? ucalloc(1, sizeof(*reply))
            : NULL;
    if (reply == NULL) {
        session->closing = true;
        return AETHER_NO_MEMORY;
    }
    *reply = (struct usb_reply){
        .control = control,
        .cookie = cookie,
        .capability = capability,
        .rights = rights,
        .deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000)};
    *session->tail = reply;
    ++session->response_count;
    session->tail = &reply->next;
    return AETHER_OK;
}

static void completed(struct usb_transfer *transfer, int status) {
    struct usb_slot *request = transfer->context;
    struct usb_session *session = request->session;
    request->inflight = false;
    --session->inflight;
    (void)respond(session,
                  (struct usb_control){.operation = USB_TRANSFER,
                                       .status = status,
                                       .actual = transfer->actual},
                  request->cookie, 0, 0);
}

static struct usb_slot *busy_endpoint(struct usb_session *session,
                                      uint8_t endpoint) {
    for (size_t i = 0; i < session->request_count; ++i)
        if (session->requests[i].inflight &&
            session->requests[i].transfer.endpoint == endpoint)
            return &session->requests[i];
    return NULL;
}

static int close_session(struct usb_session *session) {
    for (size_t i = 0; i < session->request_count && session->inflight &&
                       session->service->device;
         ++i) {
        struct usb_slot *request = &session->requests[i];
        if (!request->inflight)
            continue;
        int result = session->service->host->ops->cancel(
            session->service->host, session->service->device->address,
            &request->transfer);
        if (result != AETHER_OK && result != AETHER_NOT_FOUND)
            return result;
    }
    if (session->inflight != 0)
        return AETHER_BUSY;
    (void)aether_channel_close(session->endpoint);
    (void)aether_destroy_handle(session->endpoint);
    (void)aether_destroy_handle(session->reply);
    usb_dma_destroy(&session->buffer);
    while (session->responses != NULL) {
        struct usb_reply *reply = session->responses;
        session->responses = reply->next;
        ufree(reply);
    }
    ufree(session);
    return AETHER_OK;
}

static void connect_device(struct usb_server *server,
                           struct usb_service *service,
                           const struct aether_completion *completion,
                           aether_handle_t reply, struct usb_control control) {
    int result = service->device == NULL ? AETHER_CLOSED : AETHER_OK;
    for (struct usb_session *session = server->sessions; session != NULL;
         session = session->next)
        if (session->service == service)
            result = AETHER_BUSY;
    if (control.operation != USB_CONNECT || control.device != 0 ||
        control.status != 0 || control.flags != 0 || control.length != 0 ||
        control.offset != 0 || control.value != 0 || control.actual != 0 ||
        control.endpoint != 0 || control.type != 0)
        result = AETHER_INVALID;
    if (completion->sender_identity.uid)
        result = AETHER_DENIED;
    struct usb_session *session = NULL;
    if (result == AETHER_OK) {
        /* The host permits one simultaneous transfer per endpoint,
         * including the default control pipe. */
        size_t slots = 1U + service->device->configuration.endpoint_count;
        session =
            ucalloc(1, sizeof(*session) + slots * sizeof(*session->requests));
        if (!session)
            result = AETHER_NO_MEMORY;
        else
            session->request_count = slots;
    }
    if (result == AETHER_OK) {
        if (server->tags == UINT64_MAX)
            result = AETHER_LIMIT;
        else {
            session->tag = ++server->tags;
            int64_t endpoint =
                aether_channel_create_tagged(server->queue, session->tag);
            result = endpoint < 0 ? (int)endpoint : AETHER_OK;
            if (result == AETHER_OK)
                session->endpoint = (aether_handle_t)endpoint;
        }
    }
    if (result != AETHER_OK) {
        ufree(session);
        (void)usb_send(reply,
                       &(struct usb_control){.version = USB_PROTOCOL_VERSION,
                                             .operation = USB_CONNECT,
                                             .status = result},
                       0, 0, completion->cookie);
        (void)aether_destroy_handle(reply);
        return;
    }
    session->service = service;
    for (size_t i = 0; i < session->request_count; ++i)
        session->requests[i].session = session;
    session->id = service->device->id;
    session->reply = reply;
    session->tail = &session->responses;
    session->next = server->sessions;
    server->sessions = session;
    (void)respond(session, (struct usb_control){.operation = USB_CONNECT},
                  completion->cookie, session->endpoint, AMBUS_CHANNEL_RIGHTS);
}

static void process(struct usb_session *session,
                    const struct aether_completion *completion,
                    struct usb_control control) {
    int result = AETHER_OK;
    struct usb_service *service = session->service;
    struct usb_slot *request = NULL;
    for (size_t i = 0; i < session->request_count; ++i)
        if (session->requests[i].inflight &&
            session->requests[i].cookie == completion->cookie)
            request = &session->requests[i];
    if (service->device == NULL || session->closing)
        result = AETHER_CLOSED;
    else if (control.device != session->id || control.status != 0 ||
             control.actual != 0)
        result = AETHER_INVALID;
    else if (control.operation == USB_CANCEL && request != NULL) {
        result = service->host->ops->cancel(
            service->host, service->device->address, &request->transfer);
        if (result == AETHER_OK)
            return;
    } else if (request != NULL ||
               ((control.operation == USB_TRANSFER ||
                 control.operation == USB_CLEAR_HALT)
                    ? busy_endpoint(session, control.endpoint) != NULL
                    : session->inflight != 0 &&
                          control.operation != USB_CLOSE)) {
        result = AETHER_BUSY;
    } else if (control.operation == USB_BUFFER) {
        if (session->buffer.memory != 0 || control.length == 0 ||
            control.length > USB_MAX_TRANSFER)
            result = AETHER_INVALID;
        else
            result =
                usb_dma_create(service->host, control.length, &session->buffer);
        control.length =
            result == AETHER_OK ? (uint32_t)session->buffer.size : 0;
        control.status = result;
        (void)respond(session, control, completion->cookie,
                      result == AETHER_OK ? session->buffer.memory : 0,
                      result == AETHER_OK
                          ? AETHER_RIGHT_READ | AETHER_RIGHT_WRITE |
                                AETHER_RIGHT_MAP | AETHER_RIGHT_TRANSFER
                          : 0);
        return;
    } else if (control.operation == USB_CONFIGURATION) {
        if (session->buffer.memory == 0 ||
            service->device->configuration_length > session->buffer.size)
            result = AETHER_INVALID;
        else {
            memcpy((void *)session->buffer.mapping,
                   (void *)service->device->descriptors.mapping,
                   service->device->configuration_length);
            control.actual = service->device->configuration_length;
            control.value = service->device->topology.speed;
        }
    } else if (control.operation == USB_TRANSFER) {
        for (size_t i = 0; i < session->request_count && request == NULL; ++i)
            if (!session->requests[i].inflight)
                request = &session->requests[i];
        if (request == NULL) {
            result = AETHER_BUSY;
            goto reply;
        }
        request->transfer = (struct usb_transfer){
            .buffer = &session->buffer,
            .offset = (size_t)control.offset,
            .length = control.length,
            .timeout_ms = control.timeout_ms,
            .flags = control.flags,
            .endpoint = control.endpoint,
            .type = control.type,
            .setup = {.request_type = control.setup[0],
                      .request = control.setup[1],
                      .value = usb_get_le16(control.setup + 2),
                      .index = usb_get_le16(control.setup + 4),
                      .length = usb_get_le16(control.setup + 6)},
            .complete = completed,
            .context = request};
        bool allowed = control.endpoint == 0 && control.type == USB_CONTROL;
        const struct usb_configuration *configuration =
            &service->device->configuration;
        for (size_t i = 0; i < configuration->endpoint_count; ++i)
            allowed |=
                configuration->endpoints[i].address == control.endpoint &&
                configuration->endpoints[i].type == control.type;
        if (!allowed || control.offset > SIZE_MAX ||
            (control.type == USB_CONTROL && (control.setup[0] & 0x60U) == 0 &&
             (control.setup[1] == USB_SET_ADDRESS ||
              control.setup[1] == USB_SET_CONFIGURATION ||
              control.setup[1] == USB_SET_INTERFACE)))
            result = AETHER_INVALID;
        else {
            request->cookie = completion->cookie;
            request->inflight = true;
            ++session->inflight;
            result = service->host->ops->submit(
                service->host, service->device->address, &request->transfer);
            if (result == AETHER_OK)
                return;
            request->inflight = false;
            --session->inflight;
        }
    } else if (control.operation == USB_CLEAR_HALT) {
        result = service->host->ops->clear_halt != NULL
                     ? service->host->ops->clear_halt(service->host,
                                                      service->device->address,
                                                      control.endpoint)
                     : AETHER_NOT_SUPPORTED;
    } else if (control.operation == USB_CLOSE) {
        session->closing = true;
    } else {
        result = AETHER_NOT_SUPPORTED;
    }
reply:
    control.status = result;
    (void)respond(session, control, completion->cookie, 0, 0);
}

int usb_server_start(struct usb_server *server, aether_handle_t bus) {
    struct aether_program_info program;
    int result = aether_program_info(0, &program);
    if (result != AETHER_OK)
        return result;
    *server = (struct usb_server){.bus = bus, .namespace = program.identifier};
    int64_t handle = aether_queue_create(AETHER_QUEUE_MAX_CAPACITY);
    if (handle < 0)
        return (int)handle;
    server->queue = (aether_handle_t)handle;
    handle = aether_queue_map(server->queue, 0, 0);
    if (handle < 0) {
        (void)aether_destroy_handle(server->queue);
        server->queue = 0;
        return (int)handle;
    }
    server->mapping = (uintptr_t)handle;
    handle = aether_channel_create_tagged(server->queue, 0);
    if (handle < 0) {
        const struct aether_queue_header *header = (void *)server->mapping;
        (void)aether_unmap(0, server->mapping, header->mapping_size);
        (void)aether_destroy_handle(server->queue);
        *server = (struct usb_server){0};
        return (int)handle;
    }
    server->endpoint = (aether_handle_t)handle;
    return AETHER_OK;
}

int usb_server_attach(struct usb_server *server, struct usb_host *host,
                      struct usb_bus_device *device) {
    if (device->hub != NULL)
        return AETHER_OK;
    if (server->tags == UINT64_MAX)
        return AETHER_LIMIT;
    struct usb_service *service = ucalloc(1, sizeof(*service));
    if (service == NULL)
        return AETHER_NO_MEMORY;
    service->tag = ++server->tags;
    int64_t endpoint =
        aether_channel_create_tagged(server->queue, service->tag);
    if (endpoint < 0) {
        ufree(service);
        return (int)endpoint;
    }
    service->endpoint = (aether_handle_t)endpoint;
    service->host = host;
    service->device = device;
    service->next = server->devices;
    server->devices = service;
    return AETHER_OK;
}

static void service_name(char *name, const struct usb_server *server,
                         uint64_t id);

void usb_server_detach(struct usb_server *server, uint64_t id) {
    for (struct usb_service *service = server->devices; service != NULL;
         service = service->next) {
        if (service->device == NULL || service->device->id != id)
            continue;
        char name[AMBUS_NAME_SIZE];
        service_name(name, server, id);
        (void)ambus_unregister(server->bus, server->endpoint, name, 0);
        service->device = NULL;
        (void)aether_channel_close(service->endpoint);
        for (struct usb_session *session = server->sessions; session != NULL;
             session = session->next)
            if (session->service == service) {
                session->closing = true;
                (void)aether_channel_close(session->endpoint);
            }
        return;
    }
}

static void service_name(char *name, const struct usb_server *server,
                         uint64_t id) {
    const char prefix[] = "usb/device/";
    static const char hex[] = "0123456789abcdef";
    memcpy(name, prefix, sizeof(prefix) - 1U);
    size_t at = sizeof(prefix) - 1U;
    for (size_t i = 0; i < 16; ++i)
        name[at++] = hex[(server->namespace >> (60U - i * 4U)) & 15U];
    name[at++] = '/';
    for (size_t i = 0; i < 16; ++i)
        name[at++] = hex[(id >> (60U - i * 4U)) & 15U];
    name[at] = 0;
}

/* Report each active interface independently. Matching a composite device
 * several times does not create duplicate instances for the same parent. */
static int publish(struct usb_server *server, struct usb_service *service) {
    const struct usb_bus_device *device = service->device;
    if (!device || (service->registered &&
                    service->reported == device->configuration.interface_count))
        return AETHER_OK;
    char name[AMBUS_NAME_SIZE];
    service_name(name, server, device->id);
    if (!service->registered) {
        int result =
            ambus_register(server->bus, service->endpoint, name, service->tag);
        if (result)
            return result;
        service->registered = true;
    }
    const struct usb_identity *id = &device->identity;
    while (service->reported < device->configuration.interface_count) {
        const struct usb_interface *function =
            &device->configuration.interfaces[service->reported];
        char alias[sizeof("usb:vFFFFpFFFFdFFFFdcFFdscFFdpFFicFFiscFFipFFinFF")];
        usnprintf(
            alias, sizeof(alias),
            "usb:v%04Xp%04Xd%04Xdc%02Xdsc%02Xdp%02Xic%02Xisc%02Xip%02Xin%02X",
            id->vendor, id->product, id->revision, id->class, id->subclass,
            id->protocol, function->class, function->subclass,
            function->protocol, function->number);
        int result = ddi_report(name, alias);
        if (result)
            return result;
        ++service->reported;
    }
    return AETHER_OK;
}

int usb_server_poll(struct usb_server *server, int64_t now) {
    for (struct usb_service *service = server->devices; service;
         service = service->next) {
        int result = publish(server, service);
        if (result && result != AETHER_BUSY)
            return result;
    }
    const struct aether_queue_header *mapping = (void *)server->mapping;
    for (uint32_t budget = 0; budget < mapping->capacity; ++budget) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        int result = aether_queue_receive(
            server->queue, (void *)server->mapping, &completion, &capability);
        if (result == AETHER_BUSY)
            break;
        if (result != AETHER_OK)
            return result;
        struct usb_control control;
        struct ambus_control bus;
        if (capability == 0 && ambus_decode(&completion, &bus) == AETHER_OK) {
            if (bus.operation == AMBUS_REGISTER && bus.status != AETHER_OK)
                return bus.status;
        } else if (usb_decode(&completion, &control) == AETHER_OK) {
            if (capability != 0 &&
                completion.flags == AETHER_COMPLETION_CHANNEL) {
                for (struct usb_service *service = server->devices;
                     service != NULL; service = service->next)
                    if (service->tag == completion.tag) {
                        connect_device(server, service, &completion, capability,
                                       control);
                        capability = 0;
                        break;
                    }
            } else if (capability == 0 && completion.flags == 0) {
                for (struct usb_session *session = server->sessions;
                     session != NULL; session = session->next)
                    if (session->tag == completion.tag) {
                        process(session, &completion, control);
                        break;
                    }
            }
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
    }
    for (struct usb_session **link = &server->sessions; *link != NULL;) {
        struct usb_session *session = *link;
        while (session->responses != NULL && !session->closing) {
            struct usb_reply *reply = session->responses;
            int result =
                usb_send(session->reply, &reply->control, reply->capability,
                         reply->rights, reply->cookie);
            if (result == AETHER_BUSY && now < reply->deadline)
                break;
            session->responses = reply->next;
            --session->response_count;
            if (session->responses == NULL)
                session->tail = &session->responses;
            ufree(reply);
            if (result != AETHER_OK)
                session->closing = true;
        }
        if (now >= session->probe_at) {
            session->probe_at = now + INT64_C(100000000);
            if (aether_channel_status(session->reply) != AETHER_OK)
                session->closing = true;
        }
        if (session->closing) {
            struct usb_session *next = session->next;
            if (close_session(session) == AETHER_OK) {
                *link = next;
                continue;
            }
        }
        link = &session->next;
    }
    for (struct usb_service **link = &server->devices; *link != NULL;) {
        struct usb_service *service = *link;
        bool referenced = false;
        for (struct usb_session *session = server->sessions; session != NULL;
             session = session->next)
            referenced |= session->service == service;
        if (service->device == NULL && !referenced) {
            *link = service->next;
            (void)aether_destroy_handle(service->endpoint);
            ufree(service);
        } else {
            link = &service->next;
        }
    }
    return AETHER_OK;
}

void usb_server_stop(struct usb_server *server) {
    for (struct usb_session *session = server->sessions; session != NULL;
         session = session->next)
        session->closing = true;
    (void)usb_server_poll(server, aether_clock(AETHER_CLOCK_MONOTONIC));
    if (server->sessions != NULL)
        return;
    while (server->devices != NULL) {
        struct usb_service *service = server->devices;
        server->devices = service->next;
        if (service->device != NULL) {
            char name[AMBUS_NAME_SIZE];
            service_name(name, server, service->device->id);
            (void)ambus_unregister(server->bus, server->endpoint, name, 0);
        }
        (void)aether_channel_close(service->endpoint);
        (void)aether_destroy_handle(service->endpoint);
        ufree(service);
    }
    if (server->mapping != 0) {
        const struct aether_queue_header *header = (void *)server->mapping;
        (void)aether_unmap(0, server->mapping, header->mapping_size);
    }
    if (server->queue != 0)
        (void)aether_destroy_handle(server->queue);
    if (server->endpoint != 0) {
        (void)aether_channel_close(server->endpoint);
        (void)aether_destroy_handle(server->endpoint);
    }
    *server = (struct usb_server){0};
}
