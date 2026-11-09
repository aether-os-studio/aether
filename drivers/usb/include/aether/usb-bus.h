#ifndef AETHER_USB_BUS_H
#define AETHER_USB_BUS_H

#include <aether/usb.h>

enum usb_device_state {
    USB_DEVICE_EMPTY,
    USB_DEVICE_ADDRESSED,
    USB_DEVICE_HEAD,
    USB_DEVICE_IDENTITY,
    USB_DEVICE_CONFIG_HEAD,
    USB_DEVICE_CONFIG,
    USB_DEVICE_SET_CONFIG,
    USB_DEVICE_READY
};

struct usb_bus_device {
    uint64_t id;
    uint8_t address, port, state;
    struct usb_topology topology;
    struct usb_identity identity;
    struct usb_configuration configuration;
    struct usb_dma descriptors;
    struct usb_transfer transfer;
    uint32_t configuration_length;
    int result;
    bool done, published;
    int64_t deadline;
    struct usb_hub *hub;
};

struct usb_bus_port {
    int64_t deadline;
    uint8_t state;
    bool connected, reported;
    struct usb_bus_device *device;
};

struct usb_bus {
    struct usb_host *host;
    struct usb_bus_device *upstream;
    struct usb_bus_port *ports;
    uint64_t generation;
    uint64_t *ids;
    int64_t scan_at;
    int (*notice)(void *context, struct usb_bus_device *device, bool attached);
    void *context;
};

int usb_bus_start(struct usb_bus *bus, struct usb_host *host,
                  int (*notice)(void *, struct usb_bus_device *, bool),
                  void *context);
int usb_bus_poll(struct usb_bus *bus, int64_t now);
struct usb_bus_device *usb_bus_find(struct usb_bus *bus, uint64_t id);
int usb_bus_stop(struct usb_bus *bus);

int usb_hub_start(struct usb_bus *parent, struct usb_bus_device *device,
                  int64_t now);
int usb_hub_poll(struct usb_hub *hub, int64_t now);
int usb_hub_stop(struct usb_hub *hub);
struct usb_bus_device *usb_hub_find(struct usb_hub *hub, uint64_t id);

#endif
