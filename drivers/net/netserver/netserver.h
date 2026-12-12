#ifndef AETHER_NETSERVER_H
#define AETHER_NETSERVER_H
#include <aether/net.h>
#include <aether/ambus.h>
#include <aether/bpf.h>
#include <aether/hashmap.h>
#include <aether/umalloc.h>
#include <aether/posix.h>
#include "device.h"
#include <lwip/init.h>
#include <lwip/netif.h>
#include <lwip/tcp.h>
#include <lwip/udp.h>
#include <lwip/raw.h>
#include <lwip/pbuf.h>
#include <lwip/dhcp.h>
#include <lwip/timeouts.h>
#include <lwip/ip_addr.h>
#include <lwip/priv/tcp_priv.h>
#include <stdbool.h>

#define NET_RECEIVE_BUDGET (256U * 1024U)
#define NET_TRANSMIT_BUDGET (4U * 1024U * 1024U)
#define NET_LINK_FACTORY_TAG UINT64_MAX
#define NET_POSIX_FACTORY_TAG (UINT64_MAX - 1)
/* USB devices found to be no network card, so their sessions are left alone.
 */
#define NET_USB_IGNORED 64U

struct net_packet {
    struct net_packet *next;
    struct pbuf *buffer;
    ip_addr_t source;
    uint16_t port;
    uint32_t offset;
    uint32_t length;
    struct aether_net_address address;
    struct pbuf_custom view;
    struct pbuf *owner;
    uint8_t hop_limit;
    uint64_t timestamp;
    struct aether_net_error error;
    uint8_t payload[];
};
struct net_client;
struct net_tcp_keepalive {
    uint32_t idle, interval, count;
};
struct net_socket {
    struct net_socket *next;
    struct net_socket *packet_next;
    struct net_socket *previous;
    struct net_socket *accept_next;
    struct net_socket *accept_head;
    struct net_socket *accept_tail;
    struct net_socket *listener;
    struct net_socket *dirty_next;
    struct net_socket *dirty_previous;
    /* The peer of a connection both of whose ends are in this service. */
    struct net_socket *pair;
    struct net_client *client;
    uint64_t id;
    uint32_t protocol;
    uint32_t family;
    uint32_t interface;
    uint16_t ethernet_protocol;
    struct ubpf_instruction *filter;
    size_t filter_count;
    bool auxiliary;
    struct tcp_pcb *tcp;
    struct net_tcp_keepalive keepalive;
    struct udp_pcb *udp;
    struct raw_pcb *raw;
    uint16_t ping_id;
    bool receive_errors, timestamp;
    struct net_packet *error_head, *error_tail;
    struct net_packet *received_head;
    struct net_packet *received_tail;
    size_t received_bytes;
    size_t received_packets;
    uint32_t backlog;
    uint32_t pending;
    int error;
    /* Addresses of a paired connection, which has no protocol control block. */
    struct aether_net_address local_address, remote_address;
    bool listening;
    bool connecting;
    bool connected;
    bool eof;
    bool shut_read;
    bool shut_write;
    bool dirty;
};
struct net_response {
    struct net_response *next;
    struct aether_message message;
    /* The capability was made for this message and is dropped with it. */
    bool owned;
    bool multicast;
};

struct net_client {
    struct net_client *next;
    struct net_socket *sockets;
    struct uhashmap identifiers;
    uint64_t id;
    uint64_t owner;
    aether_handle_t reply;
    aether_handle_t session;
    struct net_response *response_head, *response_tail;
    void *transfer_bytes;
    size_t transfer_size;
    unsigned pending_multicast;
};
struct net_tx_packet {
    struct net_tx_packet *next;
    /* Keep the lwIP buffer alive while virtio's TX ring is full. */
    struct pbuf *buffer;
    size_t length;
};
struct net_rx_packet {
    struct pbuf_custom custom;
    struct net_interface *iface;
    uint16_t slot;
};
struct net_interface {
    struct net_interface *next;
    struct net_device device;
    struct aether_device_info identity;
    struct netif netif;
    struct net_rx_packet *receive;
    uint16_t receive_slots;
    struct net_tx_packet *tx_head;
    struct net_tx_packet *tx_tail;
    size_t tx_bytes;
    uint32_t route_metric;
    uint8_t route_protocol;
    uint32_t connected_metric;
    uint8_t connected_protocol;
    uint64_t rx_packets, rx_bytes, rx_errors;
    uint64_t tx_packets, tx_bytes_sent, tx_errors;
    /* The bus name of a hotplugged device; empty for one found at boot. */
    char source[AMBUS_NAME_SIZE];
    uint32_t announced;
    bool retired;
    bool awaiting_provider;
};

static inline bool net_interface_visible(const struct netif *netif) {
    const struct net_interface *iface = netif->state;
    return !iface || !iface->awaiting_provider;
}
void net_interface_set_up(struct netif *netif, bool up);

struct net_discovery {
    aether_handle_t queue, reply;
    uintptr_t mapping;
    uint64_t cookie;
    char cursor[AMBUS_NAME_SIZE];
    int64_t retry_at, deadline;
    bool pending;
};
struct net_service {
    struct net_client *wireless_client;
    struct net_interface *interfaces;
    /* Hotplugged devices still starting, and removed interfaces whose last
     * received buffers lwIP still holds. */
    struct net_interface *probing, *retired;
    aether_handle_t bus;
    struct net_discovery discovery;
    char ignored[NET_USB_IGNORED][AMBUS_NAME_SIZE];
    size_t ignored_next;
    struct net_socket *packet_sockets;
    bool standalone_dhcp;
    struct net_client *clients;
    struct net_socket *dirty_head;
    struct net_socket *dirty_tail;
    struct uhashmap clients_by_id;
    uint64_t next_client;
    uint64_t next_socket;
    uint16_t next_ping_id;
    struct uhashmap ping_identifiers;
    aether_handle_t queue;
    aether_handle_t endpoint;
    uintptr_t mapping;
    size_t mapping_size;
    uint32_t page_size;
    /* Keep one payload window alive between requests. */
    uintptr_t transfer_mapping;
    size_t transfer_size;
    struct net_client *transfer_owner;
    uint16_t next_pair_port;
};

int net_filter_install(struct net_socket *socket, const void *bytes,
                       size_t size);
int net_ping_init(struct net_socket *socket);
void net_ping_destroy(struct net_socket *socket);
int net_ping_request(struct net_socket *socket,
                     struct aether_net_control *control, void *bytes,
                     size_t capacity);
uint32_t net_filter_run(const struct net_socket *socket,
                        const struct pbuf *packet);
void net_packet_input(struct net_interface *iface, struct pbuf *packet);
int net_packet_request(struct net_socket *socket,
                       struct aether_net_control *control, void *bytes,
                       size_t capacity);
err_t net_output_frame(struct netif *netif, struct pbuf *packet);
int net_stack_init(struct net_service *service);
struct net_service *net_active_service(void);
int net_error(err_t error);
struct net_socket *net_socket_create(struct net_service *service,
                                     struct net_client *client, uint32_t family,
                                     uint32_t protocol);
void net_socket_destroy(struct net_service *service, struct net_socket *socket);
uint32_t net_socket_ready(const struct net_socket *socket);
void net_socket_changed(struct net_service *service, struct net_socket *socket);
void net_socket_quiet(struct net_service *service, struct net_socket *socket);
int net_socket_request(struct net_service *service, struct net_socket *socket,
                       struct aether_net_control *control, void *bytes,
                       size_t capacity, aether_handle_t memory,
                       uint64_t offset);
int net_interface_start(struct net_service *service,
                        struct net_interface *iface);
void net_interface_poll(struct net_service *service,
                        struct net_interface *iface);
void net_interface_stop(struct net_interface *iface);
void net_interface_remove(struct net_service *service,
                          struct net_interface *iface);
int net_usb_device_open(struct net_device *device, aether_handle_t endpoint);
int net_usb_start(struct net_service *service);
void net_link_attach(struct net_service *service,
                     const struct aether_completion *c,
                     aether_handle_t provider);
aether_handle_t net_link_queue(const struct net_device *device);
bool net_link_owned(const struct net_service *service, uint32_t index,
                    uint64_t owner, const char name[16]);
bool net_link_receive_vnet(struct net_interface *iface, uint8_t *packet,
                           size_t length, uint32_t max_frame);
void net_interface_input(struct net_interface *iface, struct pbuf *packet);
int net_usb_poll(struct net_service *service, int64_t now);
void net_netif_name(const struct netif *netif, char name[6]);
/* What an unsolicited link message reports: a new link, a carrier change, or
 * a link going away. */
enum net_link_event { NET_LINK_ADDED, NET_LINK_CHANGED, NET_LINK_REMOVED };
size_t net_link_message(struct netif *netif, enum net_link_event event,
                        void *bytes, size_t capacity);
void net_link_notify(struct net_service *service, struct netif *netif,
                     enum net_link_event event);
int net_route_request(struct net_service *service, void *bytes, size_t capacity,
                      size_t request_size, uint32_t protocol, uint32_t port,
                      uint64_t wifi_token, uint32_t wifi_flags,
                      size_t *response_size);
void net_process_request(struct net_service *service,
                         const struct aether_completion *completion,
                         aether_handle_t capability);
bool net_service_poll(struct net_service *service);
void net_client_destroy(struct net_service *service, struct net_client *client);

#endif
