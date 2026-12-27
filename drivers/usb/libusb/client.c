#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/usb-service.h>

static int receive(struct usb_client *client, struct usb_control *control,
                   aether_handle_t *capability, uint64_t *cookie, bool wait) {
    const struct aether_queue_header *header = (void *)client->mapping;
    uint64_t deadline = wait ? (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                   UINT64_C(3000000000)
                             : 0;
    for (;;) {
        struct aether_completion completion;
        int result = aether_queue_receive(client->queue, header, &completion,
                                          capability);
        if (result == AETHER_OK) {
            result = usb_decode(&completion, control);
            *cookie = completion.cookie;
            if (result == AETHER_OK &&
                ((client->id != 0 && control->device != client->id) ||
                 (*capability == 0 && completion.flags != 0)))
                result = AETHER_INVALID;
            return result;
        }
        if (result != AETHER_BUSY || !wait)
            return result;
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return AETHER_TIMED_OUT;
        (void)aether_queue_wait(client->queue, header, deadline);
    }
}

static int exchange(struct usb_client *client, aether_handle_t endpoint,
                    struct usb_control *control, aether_handle_t *capability) {
    control->version = USB_PROTOCOL_VERSION;
    control->device = client->id;
    uint32_t operation = control->operation;
    client->operation = operation;
    aether_handle_t reply =
        (operation == USB_CONNECT || operation == USB_DESCRIBE) ? client->reply
                                                                : 0;
    int result =
        usb_send(endpoint, control, reply, reply != 0 ? AETHER_RIGHT_WRITE : 0,
                 ++client->cookie);
    uint64_t cookie = 0;
    if (result == AETHER_OK)
        result = receive(client, control, capability, &cookie, true);
    if (result == AETHER_OK &&
        (control->operation != operation || cookie != client->cookie))
        result = AETHER_INVALID;
    return result == AETHER_OK ? control->status : result;
}

static int client_init(struct usb_client *client) {
    *client = (struct usb_client){0};
    int64_t handle = aether_queue_create(USB_PROTOCOL_DEPTH);
    if (handle < 0)
        return (int)handle;
    client->queue = (aether_handle_t)handle;
    handle = aether_queue_map(client->queue, 0, 0);
    int result = handle < 0 ? (int)handle : AETHER_OK;
    if (result == AETHER_OK) {
        client->mapping = (uintptr_t)handle;
        handle = aether_channel_create(client->queue);
        result = handle < 0 ? (int)handle : AETHER_OK;
        if (result == AETHER_OK)
            client->reply = (aether_handle_t)handle;
    }
    return result;
}

int usb_client_describe(aether_handle_t endpoint, uint32_t ordinal,
                        struct usb_match_info *identity, uint32_t *count) {
    struct usb_client client;
    int result = client_init(&client);
    aether_handle_t capability = 0;
    struct usb_control control = {.operation = USB_DESCRIBE, .offset = ordinal};
    if (result == AETHER_OK)
        result = exchange(&client, endpoint, &control, &capability);
    if (capability) {
        (void)aether_destroy_handle(capability);
        result = AETHER_INVALID;
    }
    if (result == AETHER_OK) {
        if (ordinal >= control.actual || control.actual > UINT8_MAX)
            result = AETHER_INVALID;
        else {
            *identity = control.identity;
            *count = control.actual;
        }
    }
    usb_client_close(&client);
    return result;
}

int usb_client_open(struct usb_client *client, aether_handle_t endpoint) {
    int result = client_init(client);
    struct usb_control control = {.operation = USB_CONNECT};
    aether_handle_t capability = 0;
    if (result == AETHER_OK)
        result = exchange(client, endpoint, &control, &capability);
    if (result == AETHER_OK && (capability == 0 || control.device == 0))
        result = AETHER_INVALID;
    if (result == AETHER_OK) {
        client->session = capability;
        capability = 0;
        client->id = control.device;
        control = (struct usb_control){.operation = USB_BUFFER,
                                       .length = USB_MAX_TRANSFER};
        result = exchange(client, client->session, &control, &capability);
    }
    if (result == AETHER_OK &&
        (capability == 0 || control.length != USB_MAX_TRANSFER))
        result = AETHER_INVALID;
    if (result == AETHER_OK) {
        client->buffer.memory = capability;
        capability = 0;
        client->buffer.size = control.length;
        int64_t handle =
            aether_map_any(0, client->buffer.memory, 0, control.length,
                           AETHER_PROT_READ | AETHER_PROT_WRITE);
        result = handle < 0 ? (int)handle : AETHER_OK;
        if (result == AETHER_OK)
            client->buffer.mapping = (uintptr_t)handle;
    }
    if (result == AETHER_OK) {
        control = (struct usb_control){.operation = USB_CONFIGURATION};
        result = exchange(client, client->session, &control, &capability);
        if (result == AETHER_OK && (control.actual > client->buffer.size ||
                                    control.value < USB_SPEED_LOW ||
                                    control.value > USB_SPEED_SUPER_PLUS))
            result = AETHER_INVALID;
        if (result == AETHER_OK) {
            client->speed = (uint8_t)control.value;
            result = usb_parse_configuration((void *)client->buffer.mapping,
                                             control.actual, client->speed,
                                             &client->configuration);
        }
    }
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (result != AETHER_OK)
        usb_client_close(client);
    return result;
}

static int start(struct usb_client *client, struct usb_control control,
                 void (*complete)(void *, int, uint32_t), void *context) {
    if (client->session == 0 || complete == NULL)
        return AETHER_INVALID;
    struct usb_client_request *request = NULL;
    for (size_t i = 0; i < USB_SESSION_TRANSFERS && request == NULL; ++i)
        if (client->requests[i].complete == NULL)
            request = &client->requests[i];
    if (request == NULL)
        return AETHER_BUSY;
    control.version = USB_PROTOCOL_VERSION;
    control.device = client->id;
    int result = usb_send(client->session, &control, 0, 0, ++client->cookie);
    if (result == AETHER_OK) {
        *request = (struct usb_client_request){.cookie = client->cookie,
                                               .operation = control.operation,
                                               .length = control.length,
                                               .complete = complete,
                                               .context = context};
        client->pending = true;
    }
    return result;
}

static void finish(struct usb_client *client,
                   struct usb_client_request *request, int status,
                   uint32_t actual) {
    void (*complete)(void *, int, uint32_t) = request->complete;
    void *context = request->context;
    *request = (struct usb_client_request){0};
    client->pending = false;
    for (size_t i = 0; i < USB_SESSION_TRANSFERS; ++i)
        client->pending |= client->requests[i].complete != NULL;
    complete(context, status, actual);
}

static void unused_complete(struct usb_transfer *transfer, int status) {
    (void)transfer;
    (void)status;
}

int usb_client_submit(struct usb_client *client,
                      const struct usb_transfer *transfer,
                      void (*complete)(void *, int, uint32_t), void *context) {
    if (transfer == NULL)
        return AETHER_INVALID;
    /* The callback comes separately, so validate a copy that carries one. */
    struct usb_transfer checked = *transfer;
    checked.complete = unused_complete;
    int result = usb_transfer_validate(&checked);
    if (result != AETHER_OK ||
        (transfer->length != 0 && transfer->buffer != &client->buffer))
        return result != AETHER_OK ? result : AETHER_INVALID;
    struct usb_control control = {.operation = USB_TRANSFER,
                                  .offset = transfer->offset,
                                  .length = transfer->length,
                                  .timeout_ms = transfer->timeout_ms,
                                  .flags = transfer->flags,
                                  .endpoint = transfer->endpoint,
                                  .type = transfer->type};
    usb_setup_encode(control.setup, &transfer->setup);
    return start(client, control, complete, context);
}

int usb_client_clear_halt(struct usb_client *client, uint8_t endpoint,
                          void (*complete)(void *, int, uint32_t),
                          void *context) {
    return start(
        client,
        (struct usb_control){.operation = USB_CLEAR_HALT, .endpoint = endpoint},
        complete, context);
}

static void fail_all(struct usb_client *client, int status) {
    for (size_t i = 0; i < USB_SESSION_TRANSFERS; ++i)
        if (client->requests[i].complete != NULL)
            finish(client, &client->requests[i], status, 0);
}

int usb_client_cancel(struct usb_client *client, void *context) {
    for (size_t i = 0; i < USB_SESSION_TRANSFERS; ++i) {
        const struct usb_client_request *r = &client->requests[i];
        if (r->complete && r->operation == USB_TRANSFER &&
            r->context == context) {
            struct usb_control cancel = {.version = USB_PROTOCOL_VERSION,
                                         .operation = USB_CANCEL,
                                         .device = client->id};
            return usb_send(client->session, &cancel, 0, 0, r->cookie);
        }
    }
    return AETHER_NOT_FOUND;
}

int usb_client_poll(struct usb_client *client) {
    if (client->session == 0)
        return AETHER_CLOSED;
    int result = AETHER_BUSY;
    for (unsigned int budget = 0;
         budget < USB_SESSION_TRANSFERS && client->pending; ++budget) {
        struct usb_control control = {0};
        aether_handle_t capability = 0;
        uint64_t cookie = 0;
        result = receive(client, &control, &capability, &cookie, false);
        if (capability != 0) {
            (void)aether_destroy_handle(capability);
            result = AETHER_INVALID;
        }
        if (result == AETHER_BUSY)
            break;
        /* A rejected cancel (e.g. the transfer already completed) does
         * not finish the original transfer or release its shared buffer. */
        if (result == AETHER_OK && control.operation == USB_CANCEL)
            continue;
        struct usb_client_request *request = NULL;
        for (size_t i = 0; i < USB_SESSION_TRANSFERS; ++i)
            if (client->requests[i].complete != NULL &&
                client->requests[i].cookie == cookie)
                request = &client->requests[i];
        if (result == AETHER_OK &&
            (request == NULL || control.operation != request->operation ||
             control.actual > request->length))
            result = AETHER_INVALID;
        if (result != AETHER_OK) {
            fail_all(client, result);
            return result;
        }
        finish(client, request, control.status, control.actual);
    }
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now >= client->probe_at) {
        client->probe_at = now + INT64_C(100000000);
        if (aether_channel_status(client->session) != AETHER_OK) {
            fail_all(client, AETHER_CLOSED);
            return AETHER_CLOSED;
        }
    }
    return AETHER_OK;
}

void usb_client_close(struct usb_client *client) {
    if (client->reply != 0)
        (void)aether_channel_close(client->reply);
    fail_all(client, AETHER_CLOSED);
    usb_configuration_destroy(&client->configuration);
    usb_dma_destroy(&client->buffer);
    if (client->mapping != 0) {
        const struct aether_queue_header *header = (void *)client->mapping;
        (void)aether_unmap(0, client->mapping, header->mapping_size);
    }
    if (client->session != 0)
        (void)aether_destroy_handle(client->session);
    if (client->reply != 0)
        (void)aether_destroy_handle(client->reply);
    if (client->queue != 0)
        (void)aether_destroy_handle(client->queue);
    *client = (struct usb_client){0};
}
