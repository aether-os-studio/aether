#ifndef AETHER_USB_H
#define AETHER_USB_H

#include <aether/types.h>
#include <stdbool.h>
#include <stddef.h>

#define USB_DIR_IN 0x80U
#define USB_ENDPOINT_NUMBER 0x0fU
#define USB_MAX_ENDPOINTS 30U
#define USB_MAX_CONFIGURATION 4096U
#define USB_MAX_TRANSFER (128U * 1024U)
#define USB_SHORT_OK 1U
#define USB_STALL (-64)
#define USB_BABBLE (-65)
#define USB_TRANSACTION_ERROR (-66)

enum usb_speed {
    USB_SPEED_LOW = 1,
    USB_SPEED_FULL,
    USB_SPEED_HIGH,
    USB_SPEED_SUPER,
    USB_SPEED_SUPER_PLUS
};

enum usb_transfer_type {
    USB_CONTROL,
    USB_ISOCHRONOUS,
    USB_BULK,
    USB_INTERRUPT
};

enum usb_descriptor_type {
    USB_DESC_DEVICE = 1,
    USB_DESC_CONFIGURATION,
    USB_DESC_STRING,
    USB_DESC_INTERFACE,
    USB_DESC_ENDPOINT,
    USB_DESC_SS_COMPANION = 48
};

enum usb_request {
    USB_GET_STATUS = 0,
    USB_CLEAR_FEATURE = 1,
    USB_SET_FEATURE = 3,
    USB_SET_ADDRESS = 5,
    USB_GET_DESCRIPTOR = 6,
    USB_SET_CONFIGURATION = 9,
    USB_SET_INTERFACE = 11
};

struct usb_setup {
    uint8_t request_type, request;
    uint16_t value, index, length;
};

struct usb_endpoint {
    uint8_t address, type, interval, burst;
    uint16_t max_packet, bytes_per_interval;
    uint8_t mult, interface;
    uint16_t reserved;
};

struct usb_interface {
    uint8_t number, class, subclass, protocol;
    uint8_t first_endpoint, endpoint_count;
};

struct usb_configuration {
    uint8_t value, attributes, interface_count, endpoint_count;
    uint16_t total_length, max_power_ma;
    struct usb_interface *interfaces;
    struct usb_endpoint *endpoints;
};

struct usb_identity {
    uint16_t vendor, product, revision, usb_version;
    uint8_t class, subclass, protocol, configurations;
    uint16_t ep0_packet;
};

struct usb_dma {
    aether_handle_t memory;
    uintptr_t mapping;
    uint64_t address;
    size_t size;
};

struct usb_transfer {
    struct usb_dma *buffer;
    size_t offset;
    /* A zero timeout leaves cancellation to the caller or disconnect. */
    uint32_t length, actual, timeout_ms, flags;
    uint8_t endpoint, type;
    struct usb_setup setup;
    void (*complete)(struct usb_transfer *transfer, int status);
    void *context;
};

struct usb_topology {
    uint32_t route;
    uint8_t root_port, speed, parent, parent_port;
    uint8_t tt_address, tt_port, depth;
    bool multi_tt;
};

struct usb_port_status {
    bool connected, enabled, changed;
    uint8_t speed;
    bool needs_warm_reset;
};

/* USB 3.x port link states, shared by PORTSC and hub GET_STATUS. */
static inline bool usb_link_needs_warm_reset(uint32_t status) {
    uint32_t pls = (status >> 5) & 15U;
    return pls == 6 /* SS.Inactive */ || pls == 10 /* Compliance */;
}

struct usb_host;
struct usb_host_ops {
    int (*port_status)(struct usb_host *host, uint8_t port,
                       struct usb_port_status *status);
    int (*port_reset)(struct usb_host *host, uint8_t port);
    int (*address)(struct usb_host *host, const struct usb_topology *topology,
                   uint8_t *device);
    int (*ep0_packet)(struct usb_host *host, uint8_t device, uint16_t packet);
    int (*configure)(struct usb_host *host, uint8_t device,
                     const struct usb_endpoint *endpoints, size_t count);
    int (*hub_configure)(struct usb_host *host, uint8_t device, uint8_t ports,
                         bool multi_tt, uint8_t think_time);
    int (*submit)(struct usb_host *host, uint8_t device,
                  struct usb_transfer *transfer);
    /* Return only after DMA stops and the completion callback has run. */
    int (*cancel)(struct usb_host *host, uint8_t device,
                  struct usb_transfer *transfer);
    int (*clear_halt)(struct usb_host *host, uint8_t device, uint8_t endpoint);
    /* Success guarantees stopped DMA and completion of outstanding requests. */
    int (*release)(struct usb_host *host, uint8_t device);
    int (*poll)(struct usb_host *host);
};

struct usb_host {
    const struct usb_host_ops *ops;
    void *state;
    aether_handle_t device;
    uint64_t dma_limit;
    uint8_t ports;
    bool coherent;
};

uint16_t usb_get_le16(const void *bytes);
uint32_t usb_get_le32(const void *bytes);
void usb_put_le16(void *bytes, uint16_t value);
void usb_put_le32(void *bytes, uint32_t value);
void usb_setup_encode(void *bytes, const struct usb_setup *setup);
int usb_parse_identity(const void *data, size_t length, uint8_t speed,
                       struct usb_identity *identity);
int usb_parse_configuration(const void *data, size_t length, uint8_t speed,
                            struct usb_configuration *configuration);
void usb_configuration_destroy(struct usb_configuration *configuration);
int usb_transfer_validate(const struct usb_transfer *transfer);
int usb_dma_create(struct usb_host *host, size_t size, struct usb_dma *buffer);
int usb_dma_sync(struct usb_host *host, struct usb_dma *buffer, size_t offset,
                 size_t length, uint32_t direction);
void usb_dma_destroy(struct usb_dma *buffer);

#endif
