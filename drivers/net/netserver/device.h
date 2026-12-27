#ifndef AETHER_NET_DEVICE_H
#define AETHER_NET_DEVICE_H

#include <aether/device.h>
#include <stdbool.h>

/* Hardware independent packet source callback.  A backend may retain the
 * source buffer until completion, so callers must keep its context alive. */
typedef bool (*net_device_fill)(void *source, void *destination,
                                uint32_t length);
typedef void (*net_device_complete)(void *context, int result, uint32_t length);
typedef void (*net_device_rx_callback)(void *context, const void *data,
                                       uint32_t length, uint16_t slot);

struct net_device_info {
    uint8_t mac[6];
    uint16_t mtu;
    uint32_t max_frame;
    bool link_up, wireless;
    uint16_t rx_capacity;
    uint16_t rx_retained;
};

struct net_device_ops {
    int (*transmit_fill)(void *context, uint32_t length, net_device_fill fill,
                         void *source, void *completion_context,
                         net_device_complete complete);
    int (*poll)(void *context);
    void (*kick)(void *context);
    void (*set_rx_callback)(void *context, net_device_rx_callback callback,
                            void *callback_context);
    void (*release_rx)(void *context, uint16_t slot);
    void (*get_info)(void *context, struct net_device_info *info);
    /* Optional: AETHER_BUSY while a device opened in the background starts. */
    int (*ready)(void *context);
    void (*stop)(void *context);
    void (*destroy)(void *context);
};

/* Backend state survives stop until its last retained RX buffer is returned.
 * The service neither embeds nor knows any particular driver's storage. */
struct net_device {
    const struct net_device_ops *ops;
    void *context;
    bool failed, stopped, stopping;
};

/* Open the first supported network device described by one kernel device
 * record. Unsupported records return AETHER_NOT_FOUND and can be skipped.
 * Temporary BUSY errors are retried for up to one second; a device that stays
 * busy returns AETHER_TIMED_OUT. Failed backend opens must release their state.
 */
int net_device_open(struct net_device *device, aether_handle_t authority,
                    const struct aether_device_info *info);
int net_device_transmit_fill(struct net_device *device, uint32_t length,
                             net_device_fill fill, void *source, void *context,
                             net_device_complete complete);
int net_device_poll(struct net_device *device);
void net_device_kick(struct net_device *device);
void net_device_set_rx_callback(struct net_device *device,
                                net_device_rx_callback callback, void *context);
void net_device_release_rx(struct net_device *device, uint16_t slot);
void net_device_get_info(const struct net_device *device,
                         struct net_device_info *info);
int net_device_ready(const struct net_device *device);
void net_device_stop(struct net_device *device);

#endif
