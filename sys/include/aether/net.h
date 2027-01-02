#ifndef AETHER_NET_H
#define AETHER_NET_H

#include <aether/ipc.h>
#include <aether/device.h>

#define AETHER_NET_VERSION UINT32_C(0x4e450001)
#define AETHER_NET_TRANSFER_MAX 65536U
#define AETHER_NET_WINDOW_MAX (4U * 1024U * 1024U)
#define AETHER_NET_READABLE 1U
#define AETHER_NET_WRITABLE 2U
#define AETHER_NET_ERROR 4U
#define AETHER_NET_HANGUP 8U
#define AETHER_NET_PEEK 16U
#define AETHER_NET_TRUNCATED 32U
#define AETHER_NET_ERRQUEUE 64U
#define AETHER_NET_ERROR_INFO 128U
#define AETHER_NET_READ_HANGUP 256U
#define AETHER_NET_REPLY_STATE 512U
#define AETHER_NET_EOF 1024U
#define AETHER_NET_SHARED 2048U
#define AETHER_NET_STATE_SHIFT 12U
#define AETHER_NET_HOPLIMIT_SHIFT 24U
#define AETHER_NET_TCP 1U
#define AETHER_NET_UDP 2U
#define AETHER_NET_ROUTE 3U
#define AETHER_NET_PACKET_RAW 4U
#define AETHER_NET_PACKET_DGRAM 5U
#define AETHER_NET_PING 6U

enum aether_net_tcp_option {
    AETHER_NET_TCP_KEEPIDLE = 0x10004,
    AETHER_NET_TCP_KEEPINTVL,
    AETHER_NET_TCP_KEEPCNT,
};

enum aether_net_status {
    AETHER_NET_ADDRESS_IN_USE = -243,
    AETHER_NET_CONNECTION_REFUSED = -242,
    AETHER_NET_NOT_CONNECTED = -241,
    AETHER_NET_ALREADY_CONNECTED = -240,
    AETHER_NET_CONNECTION_RESET = -232,
    AETHER_NET_NETWORK_UNREACHABLE = -231,
    AETHER_NET_MESSAGE_SIZE = -230,
};

/* Appended after the offered payload on an error-queue receive. */
struct aether_net_error {
    uint32_t error;
    uint32_t info;
    uint8_t origin, type, code, reserved;
    uint32_t padding;
    uint16_t family;
    uint16_t port;
    uint8_t offender[16];
    uint32_t scope;
};

enum aether_net_operation {
    AETHER_NET_HELLO = 1,
    AETHER_NET_CREATE,
    AETHER_NET_CLOSE,
    AETHER_NET_BIND,
    AETHER_NET_CONNECT,
    AETHER_NET_LISTEN,
    AETHER_NET_ACCEPT,
    AETHER_NET_SEND,
    AETHER_NET_RECEIVE,
    AETHER_NET_ADDRESS,
    AETHER_NET_STATUS,
    AETHER_NET_SHUTDOWN,
    AETHER_NET_OPTION,
    AETHER_NET_INTERFACES,
    AETHER_NET_ROUTING,
    AETHER_NET_EVENT,
    AETHER_NET_TCP_INFO,
    AETHER_NET_PENDING,
    AETHER_NET_SET_LINK_UP,
    AETHER_NET_WIFI_REGISTER,
    AETHER_NET_WIFI_CLOSE,
    AETHER_NET_WIFI_EVENT,
    AETHER_NET_WIFI_LINK,
    AETHER_NET_GET_OPTION,
    /* Attach a single read/write capability to a session. Subsequent TCP
     * SEND/RECEIVE requests set AETHER_NET_SHARED and put the offset in value.
     */
    AETHER_NET_ATTACH,
    AETHER_NET_DISCONNECT,
    AETHER_NET_RESOLVE,
    AETHER_NET_DNS_QUERY
};

#define AETHER_NET_CONTROL_SERVICE "net/control"

struct aether_net_tcp_info {
    uint32_t state, options, retransmits, window_scale;
    uint32_t mss, unacked, rto_us, rtt_us, rttvar_us;
    uint32_t congestion_window, slow_start_threshold, receive_window;
};

/* Addresses and ports use network byte order; family and scope use host order.
 */
struct aether_net_address {
    uint16_t family;
    uint16_t port;
    uint8_t bytes[16];
    uint32_t scope;
};

/* One control fits the IPC inline area. Payloads travel in a memory capability.
 */
struct aether_net_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t flags;
    uint64_t socket;
    uint32_t length;
    uint32_t value;
    struct aether_net_address address;
    uint64_t reserved;
};
_Static_assert(sizeof(struct aether_net_control) == AETHER_IPC_CONTROL_SIZE,
               "network control must fit in an IPC completion");

enum aether_net_interface_flags {
    AETHER_NET_INTERFACE_UP = 1U,
    AETHER_NET_INTERFACE_LINK_UP = 2U,
    AETHER_NET_INTERFACE_WIRELESS = 4U,
    AETHER_NET_INTERFACE_LOOPBACK = 8U,
    AETHER_NET_INTERFACE_MULTICAST = 16U,
    AETHER_NET_INTERFACE_BROADCAST = 32U,
};

struct aether_net_interface {
    uint32_t index;
    uint32_t flags;
    uint32_t mtu;
    uint8_t mac[6];
    char name[6];
    uint32_t address;
    uint32_t netmask;
    uint32_t gateway;
    uint8_t address6[16];
    struct aether_device_info device;
};
#endif
