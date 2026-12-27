#ifndef AETHER_USB_SERVICE_H
#define AETHER_USB_SERVICE_H

#include <aether/usb-bus.h>
#include <aether/usb-protocol.h>

struct usb_service;
struct usb_session;
struct usb_server {
    aether_handle_t bus, queue, endpoint;
    uintptr_t mapping;
    uint64_t tags, namespace;
    struct usb_service *devices;
    struct usb_session *sessions;
};

int usb_server_start(struct usb_server *server, aether_handle_t bus);
int usb_server_attach(struct usb_server *server, struct usb_host *host,
                      struct usb_bus_device *device);
void usb_server_detach(struct usb_server *server, uint64_t id);
int usb_server_poll(struct usb_server *server, int64_t now);
void usb_server_stop(struct usb_server *server);

struct usb_client_request {
    uint64_t cookie;
    uint32_t operation, length;
    void (*complete)(void *context, int status, uint32_t actual);
    void *context;
};

/* pending means any request is outstanding, at most one per endpoint. */
struct usb_client {
    aether_handle_t queue, reply, session;
    uintptr_t mapping;
    struct usb_dma buffer;
    struct usb_configuration configuration;
    uint64_t id, cookie;
    int64_t probe_at;
    uint32_t operation;
    uint8_t speed;
    bool pending;
    struct usb_client_request requests[USB_SESSION_TRANSFERS];
};

int usb_client_open(struct usb_client *client, aether_handle_t endpoint);
int usb_client_describe(aether_handle_t endpoint, uint32_t ordinal,
                        struct usb_match_info *identity, uint32_t *count);
int usb_client_submit(struct usb_client *client,
                      const struct usb_transfer *transfer,
                      void (*complete)(void *, int, uint32_t), void *context);
int usb_client_clear_halt(struct usb_client *client, uint8_t endpoint,
                          void (*complete)(void *, int, uint32_t),
                          void *context);
/* Cancel the transfer identified by its callback context. Its normal
 * completion releases the DMA buffer, including when completion races cancel.
 */
int usb_client_cancel(struct usb_client *client, void *context);
int usb_client_poll(struct usb_client *client);
void usb_client_close(struct usb_client *client);

#endif
