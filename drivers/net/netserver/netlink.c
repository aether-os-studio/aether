#include "netserver.h"
#include "wifi.h"
#include <aether/string.h>
#include <aether/wireless.h>
#include <lwip/inet.h>

#define NLM_F_REQUEST 1U
#define NLM_F_MULTI 2U
#define NLM_F_ACK 4U
#define NLM_F_DUMP 0x300U
#define NLMSG_ERROR 2U
#define NLMSG_DONE 3U
#define NETLINK_GENERIC 16U
#define CTRL_CMD_GETFAMILY 3U
#define CTRL_ATTR_FAMILY_ID 1U
#define CTRL_ATTR_FAMILY_NAME 2U
#define CTRL_ATTR_VERSION 3U
#define CTRL_ATTR_HDRSIZE 4U
#define CTRL_ATTR_MAXATTR 5U
#define CTRL_ATTR_OPS 6U
#define CTRL_ATTR_MCAST_GROUPS 7U
#define GENL_FAMILY_NLCTRL 16U
#define GENL_FAMILY_ETHTOOL 22U
#define RTM_NEWLINK 16U
#define RTM_DELLINK 17U
#define RTM_GETLINK 18U
#define RTM_SETLINK 19U
#define RTM_NEWADDR 20U
#define RTM_DELADDR 21U
#define RTM_GETADDR 22U
#define RTM_NEWROUTE 24U
#define RTM_DELROUTE 25U
#define RTM_GETROUTE 26U
#define RTM_NEWRULE 32U
#define RTM_DELRULE 33U
#define RTM_GETRULE 34U

struct nl_header {
    uint32_t length;
    uint16_t type, flags;
    uint32_t sequence, pid;
};
struct genl_header {
    uint8_t command;
    uint8_t version;
    uint16_t reserved;
};
struct nl_attribute {
    uint16_t length, type;
};
struct nl_link {
    uint8_t family, pad;
    uint16_t type;
    int32_t index;
    uint32_t flags, change;
};
struct nl_addr {
    uint8_t family, prefix, flags, scope;
    uint32_t index;
};
struct nl_route {
    uint8_t family, dst_len, src_len, tos, table, protocol, scope, type;
    uint32_t flags;
};
struct writer {
    uint8_t *bytes;
    size_t capacity, used, message;
    bool failed;
};

static size_t aligned(size_t length) { return (length + 3U) & ~(size_t)3U; }
static void append(struct writer *writer, const void *bytes, size_t length) {
    size_t room = aligned(length);
    if (room > writer->capacity - writer->used) {
        writer->failed = true;
        return;
    }
    memcpy(writer->bytes + writer->used, bytes, length);
    memset(writer->bytes + writer->used + length, 0, room - length);
    writer->used += room;
}
static void begin(struct writer *writer, const struct nl_header *request,
                  uint16_t type) {
    writer->message = writer->used;
    struct nl_header header = {
        .length = sizeof(header),
        .type = type,
        .flags = (request->flags & NLM_F_DUMP) != 0 ? NLM_F_MULTI : 0,
        .sequence = request->sequence,
        /* The payload header identifies the recipient; sockaddr_nl identifies
         * the kernel sender separately. */
        .pid = request->pid};
    append(writer, &header, sizeof(header));
}
static void finish(struct writer *writer) {
    if (!writer->failed) {
        struct nl_header *header = (void *)(writer->bytes + writer->message);
        header->length = (uint32_t)(writer->used - writer->message);
    }
}
static void attribute(struct writer *writer, uint16_t type, const void *bytes,
                      size_t length) {
    if (length > UINT16_MAX - sizeof(struct nl_attribute)) {
        writer->failed = true;
        return;
    }
    struct nl_attribute attr = {.length = (uint16_t)(sizeof(attr) + length),
                                .type = type};
    if (aligned(attr.length) > writer->capacity - writer->used) {
        writer->failed = true;
        return;
    }
    memcpy(writer->bytes + writer->used, &attr, sizeof(attr));
    memcpy(writer->bytes + writer->used + sizeof(attr), bytes, length);
    size_t padding = aligned(attr.length) - attr.length;
    memset(writer->bytes + writer->used + attr.length, 0, padding);
    writer->used += aligned(attr.length);
}
void net_netif_name(const struct netif *netif, char name[6]) {
    memset(name, 0, 6);
    name[0] = netif->name[0];
    name[1] = netif->name[1];
    if (name[0] == 'l' && name[1] == 'o')
        return;
    uint8_t number = netif->num;
    size_t position = 2;
    if (number >= 100)
        name[position++] = (char)('0' + number / 100U);
    if (number >= 10)
        name[position++] = (char)('0' + number / 10U % 10U);
    name[position] = (char)('0' + number % 10U);
}
static uint8_t prefix_length(uint32_t network_mask) {
    uint32_t mask = lwip_ntohl(network_mask);
    uint8_t length = 0;
    while ((mask & UINT32_C(0x80000000)) != 0) {
        ++length;
        mask <<= 1;
    }
    return length;
}
static void link_info(struct writer *writer, const struct nl_header *request,
                      struct netif *netif, uint16_t type, uint32_t change) {
    char name[6];
    net_netif_name(netif, name);
    bool loopback = name[0] == 'l' && name[1] == 'o';
    struct nl_link info = {.family = 0,
                           .type = loopback ? 772 : 1,
                           .index = netif_get_index(netif),
                           .change = change,
                           .flags = (loopback ? 8U : 0x1002U) |
                                    (netif_is_up(netif) ? 1U : 0U) |
                                    (netif_is_link_up(netif) ? 0x10040U : 0U)};
    begin(writer, request, type);
    append(writer, &info, sizeof(info));
    attribute(writer, 3, name, strlen(name) + 1); /* IFLA_IFNAME */
    uint32_t mtu = netif->mtu;
    attribute(writer, 4, &mtu, sizeof(mtu));
    uint32_t tx_queue_length = loopback ? 1000U : 1000U;
    attribute(writer, 13, &tx_queue_length, sizeof(tx_queue_length));
    const char qdisc[] = "noqueue";
    attribute(writer, 6, qdisc, sizeof(qdisc));
    uint8_t link_mode = 0;
    attribute(writer, 17, &link_mode, sizeof(link_mode));
    uint8_t mac[6] = {0};
    memcpy(mac, netif->hwaddr, netif->hwaddr_len <= 6 ? netif->hwaddr_len : 6);
    attribute(writer, 1, mac, sizeof(mac));
    uint8_t broadcast[6] = {0};
    if (!loopback)
        memset(broadcast, 0xff, sizeof(broadcast));
    attribute(writer, 2, broadcast, sizeof(broadcast));
    uint8_t operational = netif_is_link_up(netif) ? 6 : 2;
    attribute(writer, 16, &operational, sizeof(operational));
    uint8_t carrier = netif_is_link_up(netif) ? 1 : 0;
    attribute(writer, 33, &carrier, sizeof(carrier));
    uint32_t carrier_changes = 0;
    attribute(writer, 35, &carrier_changes, sizeof(carrier_changes));
    uint8_t proto_down = 0;
    attribute(writer, 39, &proto_down, sizeof(proto_down));
    uint32_t promiscuity = 0;
    attribute(writer, 30, &promiscuity, sizeof(promiscuity));
    uint32_t num_queues = 1;
    attribute(writer, 31, &num_queues, sizeof(num_queues));
    attribute(writer, 32, &num_queues, sizeof(num_queues));
    finish(writer);
}
static void address_info(struct writer *writer, const struct nl_header *request,
                         struct netif *netif, uint8_t family) {
    if (family == 0 || family == 2) {
        uint32_t ip = netif_ip4_addr(netif)->addr;
        if (ip != 0) {
            struct nl_addr info = {
                .family = 2,
                .prefix = prefix_length(netif_ip4_netmask(netif)->addr),
                .index = netif_get_index(netif),
                .flags = 0x80,
                .scope = (lwip_ntohl(ip) >> 24) == 127 ? 254 : 0};
            begin(writer, request, RTM_NEWADDR);
            append(writer, &info, sizeof(info));
            attribute(writer, 1, &ip, sizeof(ip));
            attribute(writer, 2, &ip, sizeof(ip));
            uint32_t broadcast = ip | ~netif_ip4_netmask(netif)->addr;
            attribute(writer, 4, &broadcast, sizeof(broadcast));
            char name[6];
            net_netif_name(netif, name);
            attribute(writer, 3, name, strlen(name) + 1);
            uint32_t cache[4] = {UINT32_MAX, UINT32_MAX, 0, 0};
            attribute(writer, 6, cache, sizeof(cache));
            finish(writer);
        }
    }
    if (family == 0 || family == 10) {
        for (int index = 0; index < LWIP_IPV6_NUM_ADDRESSES; ++index) {
            uint8_t state = netif_ip6_addr_state(netif, index);
            if (state == IP6_ADDR_INVALID)
                continue;
            const ip6_addr_t *ip = netif_ip6_addr(netif, index);
            struct nl_addr info = {
                .family = 10,
                .prefix = ip6_addr_isloopback(ip) ? 128 : 64,
                .index = netif_get_index(netif),
                .scope = ip6_addr_isloopback(ip)
                             ? 254
                             : (ip6_addr_islinklocal(ip) ? 253 : 0),
                .flags = ip6_addr_istentative(state) ? 0x40 : 0};
            begin(writer, request, RTM_NEWADDR);
            append(writer, &info, sizeof(info));
            attribute(writer, 1, ip->addr, 16);
            attribute(writer, 2, ip->addr, 16);
            finish(writer);
        }
    }
}
static void route_info(struct writer *writer, const struct nl_header *request,
                       struct netif *netif, uint8_t family) {
    uint32_t index = netif_get_index(netif);
    struct net_interface *iface = netif->name[0] != 'l' ? netif->state : NULL;
    if ((family == 0 || family == 2) && netif_ip4_addr(netif)->addr != 0) {
        uint32_t ip = netif_ip4_addr(netif)->addr;
        uint32_t destination = ip & netif_ip4_netmask(netif)->addr;
        struct nl_route route = {
            .family = 2,
            .dst_len = prefix_length(netif_ip4_netmask(netif)->addr),
            .table = 254,
            .protocol = iface != NULL && iface->connected_protocol != 0
                            ? iface->connected_protocol
                            : 2,
            .scope = 253,
            .type = 1};
        begin(writer, request, RTM_NEWROUTE);
        append(writer, &route, sizeof(route));
        attribute(writer, 1, &destination, sizeof(destination));
        attribute(writer, 4, &index, sizeof(index));
        attribute(writer, 7, &ip, sizeof(ip));
        if (iface != NULL && iface->connected_metric != 0)
            attribute(writer, 6, &iface->connected_metric,
                      sizeof(iface->connected_metric));
        finish(writer);
        uint32_t gateway = netif_ip4_gw(netif)->addr;
        if (netif == netif_default && gateway != 0) {
            route.dst_len = 0;
            route.scope = 0;
            route.protocol = iface != NULL && iface->route_protocol != 0
                                 ? iface->route_protocol
                                 : 16;
            begin(writer, request, RTM_NEWROUTE);
            append(writer, &route, sizeof(route));
            attribute(writer, 5, &gateway, sizeof(gateway));
            attribute(writer, 4, &index, sizeof(index));
            if (iface != NULL && iface->route_metric != 0)
                attribute(writer, 6, &iface->route_metric,
                          sizeof(iface->route_metric));
            finish(writer);
        }
    }
    if (family == 0 || family == 10) {
        for (int number = 0; number < LWIP_IPV6_NUM_ADDRESSES; ++number) {
            if (!ip6_addr_isvalid(netif_ip6_addr_state(netif, number)))
                continue;
            const ip6_addr_t *ip = netif_ip6_addr(netif, number);
            struct nl_route route = {.family = 10,
                                     .dst_len =
                                         ip6_addr_isloopback(ip) ? 128 : 64,
                                     .table = 254,
                                     .protocol = 2,
                                     .scope = 253,
                                     .type = 1};
            uint32_t destination[4] = {ip->addr[0], ip->addr[1], 0, 0};
            if (route.dst_len == 128)
                memcpy(destination, ip->addr, 16);
            begin(writer, request, RTM_NEWROUTE);
            append(writer, &route, sizeof(route));
            attribute(writer, 1, destination, 16);
            attribute(writer, 4, &index, sizeof(index));
            uint32_t metric = 256;
            attribute(writer, 6, &metric, sizeof(metric));
            finish(writer);
        }
    }
}

static bool attribute_string(const uint8_t *bytes, size_t length,
                             uint16_t wanted, const char **value,
                             size_t *value_length);

static struct netif *netif_by_index(int32_t index) {
    struct netif *netif;
    NETIF_FOREACH(netif) {
        if (net_interface_visible(netif) && netif_get_index(netif) == index)
            return netif;
    }
    return NULL;
}

static int apply_link_request(const uint8_t *payload, size_t length) {
    if (length < sizeof(struct nl_link))
        return 22;
    struct nl_link link;
    memcpy(&link, payload, sizeof(link));
    struct netif *netif = netif_by_index(link.index);
    if (netif == NULL) {
        const char *requested_name = NULL;
        size_t requested_length = 0;
        if (attribute_string(payload + sizeof(link), length - sizeof(link), 3,
                             &requested_name, &requested_length) &&
            requested_length > 0) {
            struct netif *candidate;
            NETIF_FOREACH(candidate) {
                char name[6];
                net_netif_name(candidate, name);
                if (requested_length == strlen(name) + 1 &&
                    memcmp(requested_name, name, requested_length) == 0) {
                    netif = candidate;
                    break;
                }
            }
        }
    }
    if (netif == NULL)
        return 19;
    uint32_t wanted_mtu = netif->mtu;
    const char *mtu = NULL;
    size_t size = 0;
    if (attribute_string(payload + sizeof(link), length - sizeof(link), 4, &mtu,
                         &size)) {
        if (size != sizeof(wanted_mtu))
            return 22;
        memcpy(&wanted_mtu, mtu, sizeof(wanted_mtu));
        uint32_t maximum = UINT16_MAX;
        if (netif->name[0] != 'l') {
            struct net_interface *iface = netif->state;
            struct net_device_info info;
            net_device_get_info(&iface->device, &info);
            maximum = info.mtu;
        }
        if (wanted_mtu < 68 || wanted_mtu > maximum)
            return 22;
    }
    netif->mtu = (uint16_t)wanted_mtu;
    if ((link.change & 1U) != 0)
        net_interface_set_up(netif, (link.flags & 1U) != 0);
    return 0;
}
static void error_reply(struct writer *writer, const struct nl_header *request,
                        int error) {
    begin(writer, request, NLMSG_ERROR);
    int32_t status = -error;
    append(writer, &status, sizeof(status));
    append(writer, request, sizeof(*request));
    finish(writer);
}

static bool attribute_string(const uint8_t *bytes, size_t length,
                             uint16_t wanted, const char **value,
                             size_t *value_length) {
    for (size_t offset = 0; offset + sizeof(struct nl_attribute) <= length;) {
        struct nl_attribute attribute;
        memcpy(&attribute, bytes + offset, sizeof(attribute));
        if (attribute.length < sizeof(attribute) ||
            attribute.length > length - offset)
            return false;
        size_t payload = attribute.length - sizeof(attribute);
        if ((attribute.type & 0x3fffU) == wanted) {
            *value = (const char *)(bytes + offset + sizeof(attribute));
            *value_length = payload;
            return true;
        }
        size_t step = aligned(attribute.length);
        if (step > length - offset)
            return false;
        offset += step;
    }
    return false;
}

static bool attribute_u32(const uint8_t *bytes, size_t length, uint16_t wanted,
                          uint32_t *value) {
    const char *payload = NULL;
    size_t size = 0;
    if (!attribute_string(bytes, length, wanted, &payload, &size) ||
        size != sizeof(*value))
        return false;
    memcpy(value, payload, sizeof(*value));
    return true;
}

static int apply_address(const struct nl_header *request,
                         const uint8_t *payload, size_t length) {
    if (length < sizeof(struct nl_addr))
        return 22;
    struct nl_addr address;
    memcpy(&address, payload, sizeof(address));
    struct netif *netif = netif_by_index((int32_t)address.index);
    if (netif == NULL)
        return 19;
    const char *local = NULL;
    size_t size = 0;
    bool found = attribute_string(payload + sizeof(address),
                                  length - sizeof(address), 2, &local, &size);
    if (!found)
        found = attribute_string(payload + sizeof(address),
                                 length - sizeof(address), 1, &local, &size);
    if (!found)
        return 22;
    bool remove = request->type == RTM_DELADDR;
    if (address.family == 2) {
        if (size != 4 || address.prefix > 32)
            return 22;
        ip4_addr_t ip, mask;
        memcpy(&ip.addr, local, 4);
        mask.addr = lwip_htonl(
            address.prefix == 0 ? 0 : UINT32_MAX << (32U - address.prefix));
        if (remove) {
            if (netif_ip4_addr(netif)->addr != ip.addr ||
                netif_ip4_netmask(netif)->addr != mask.addr)
                return 99;
            ip4_addr_t zero = {0};
            netif_set_addr(netif, &zero, &zero, &zero);
        } else {
            if (netif_ip4_addr(netif)->addr == ip.addr &&
                (request->flags & 0x200U) != 0)
                return 17;
            if (netif_ip4_addr(netif)->addr != 0 &&
                netif_ip4_addr(netif)->addr != ip.addr &&
                (request->flags & 0x100U) == 0)
                return 28; /* lwIP has one primary IPv4 address per interface.
                            */
            netif_set_addr(netif, &ip, &mask, netif_ip4_gw(netif));
        }
        return 0;
    }
    if (address.family == 10) {
        if (size != 16 || address.prefix != 64)
            return 95;
        ip6_addr_t ip = {0};
        memcpy(ip.addr, local, 16);
        int slot = -1, empty = -1;
        for (int i = 0; i < LWIP_IPV6_NUM_ADDRESSES; ++i) {
            if (netif_ip6_addr_state(netif, i) == IP6_ADDR_INVALID)
                empty = i;
            else if (memcmp(netif_ip6_addr(netif, i)->addr, ip.addr, 16) == 0)
                slot = i;
        }
        if (remove) {
            if (slot < 0)
                return 99;
            netif_ip6_addr_set_state(netif, (s8_t)slot, IP6_ADDR_INVALID);
        } else {
            if (slot >= 0 && (request->flags & 0x200U) != 0)
                return 17;
            if (slot < 0)
                slot = empty;
            if (slot < 0)
                return 28;
            netif_ip6_addr_set(netif, (s8_t)slot, &ip);
            netif_ip6_addr_set_state(netif, (s8_t)slot,
                                     (address.flags & 2U) != 0
                                         ? IP6_ADDR_PREFERRED
                                         : IP6_ADDR_TENTATIVE);
        }
        return 0;
    }
    return 97;
}

static int apply_route(const struct nl_header *request, const uint8_t *payload,
                       size_t length) {
    if (length < sizeof(struct nl_route))
        return 22;
    struct nl_route route;
    memcpy(&route, payload, sizeof(route));
    if (route.family != 2)
        return 97;
    if (route.src_len != 0 || route.tos != 0 || route.type != 1 ||
        route.dst_len > 32)
        return 95;
    payload += sizeof(route);
    length -= sizeof(route);
    uint32_t table = route.table;
    (void)attribute_u32(payload, length, 15, &table);
    if (table != 254)
        return 95;
    uint32_t index = 0, gateway = 0, destination = 0, metric = 0;
    (void)attribute_u32(payload, length, 4, &index);
    (void)attribute_u32(payload, length, 5, &gateway);
    (void)attribute_u32(payload, length, 1, &destination);
    (void)attribute_u32(payload, length, 6, &metric);
    struct netif *netif = netif_by_index((int32_t)index);
    if (netif == NULL)
        return 19;
    struct net_interface *iface = netif->name[0] != 'l' ? netif->state : NULL;
    bool remove = request->type == RTM_DELROUTE;
    if (route.dst_len == 0 && destination == 0) {
        if (remove && netif_ip4_gw(netif)->addr != gateway)
            return 3;
        if (!remove && netif_ip4_gw(netif)->addr != 0 &&
            (request->flags & 0x200U) != 0)
            return 17;
        ip4_addr_t ip = {.addr = remove ? 0 : gateway};
        netif_set_gw(netif, &ip);
        if (!remove)
            netif_set_default(netif);
        if (iface != NULL) {
            iface->route_metric = metric;
            iface->route_protocol = route.protocol;
        }
        return 0;
    }
    if (gateway == 0 &&
        route.dst_len == prefix_length(netif_ip4_netmask(netif)->addr) &&
        destination ==
            (netif_ip4_addr(netif)->addr & netif_ip4_netmask(netif)->addr)) {
        if (remove)
            return 95; /* A connected route follows its address lifetime. */
        if (iface != NULL) {
            iface->connected_metric = metric;
            iface->connected_protocol = route.protocol;
        }
        return 0;
    }
    return 95;
}

static bool attribute_u16(const uint8_t *bytes, size_t length, uint16_t wanted,
                          uint16_t *value) {
    const char *payload = NULL;
    size_t size = 0;
    if (!attribute_string(bytes, length, wanted, &payload, &size) ||
        size < sizeof(*value))
        return false;
    memcpy(value, payload, sizeof(*value));
    return true;
}

static void generic_family_info(struct writer *writer,
                                const struct nl_header *request,
                                uint16_t family_id, const char *name) {
    struct genl_header generic = {.command = 1U, /* CTRL_CMD_NEWFAMILY */
                                  .version = 2,
                                  .reserved = 0};
    begin(writer, request, GENL_FAMILY_NLCTRL);
    append(writer, &generic, sizeof(generic));
    attribute(writer, CTRL_ATTR_FAMILY_ID, &family_id, sizeof(family_id));
    attribute(writer, CTRL_ATTR_FAMILY_NAME, name, strlen(name) + 1);
    uint32_t version = 1;
    attribute(writer, CTRL_ATTR_VERSION, &version, sizeof(version));
    uint32_t header_size = 0;
    attribute(writer, CTRL_ATTR_HDRSIZE, &header_size, sizeof(header_size));
    uint32_t max_attribute = 0;
    attribute(writer, CTRL_ATTR_MAXATTR, &max_attribute, sizeof(max_attribute));
    finish(writer);
}

static void wireless_family_info(struct writer *writer,
                                 const struct nl_header *request,
                                 const struct nlmsghdr *family, bool dump) {
    struct nl_header header;
    memcpy(&header, family, sizeof(header));
    size_t start = writer->used;
    append(writer, family, header.length);
    if (!writer->failed) {
        struct nl_header *reply = (void *)(writer->bytes + start);
        reply->pid = request->pid;
        reply->sequence = request->sequence;
        reply->flags = dump ? NLM_F_MULTI : 0;
    }
}

static bool generic_family_request(struct writer *writer,
                                   const struct nl_header *request,
                                   const uint8_t *payload, size_t length,
                                   bool wifi) {
    if (request->type != GENL_FAMILY_NLCTRL ||
        length < sizeof(struct genl_header))
        return false;
    struct genl_header generic;
    memcpy(&generic, payload, sizeof(generic));
    if (generic.command != CTRL_CMD_GETFAMILY)
        return false;
    const char *name = NULL;
    size_t name_length = 0;
    uint16_t family_id = 0;
    bool by_name =
        attribute_string(payload + sizeof(generic), length - sizeof(generic),
                         CTRL_ATTR_FAMILY_NAME, &name, &name_length);
    bool by_id =
        attribute_u16(payload + sizeof(generic), length - sizeof(generic),
                      CTRL_ATTR_FAMILY_ID, &family_id);
    const struct nlmsghdr *family = wifi ? net_wifi_family() : NULL;
    if (family && ((by_id && family_id == AETHER_WIFI_FAMILY) ||
                   (by_name && name_length == sizeof("nl80211") &&
                    !memcmp(name, "nl80211", name_length)))) {
        wireless_family_info(writer, request, family, false);
        return true;
    }
    if (by_name) {
        if (name_length == strlen("nlctrl") + 1 &&
            memcmp(name, "nlctrl", name_length) == 0) {
            generic_family_info(writer, request, GENL_FAMILY_NLCTRL, "nlctrl");
            return true;
        }
        if (name_length == strlen("ethtool") + 1 &&
            memcmp(name, "ethtool", name_length) == 0) {
            generic_family_info(writer, request, GENL_FAMILY_ETHTOOL,
                                "ethtool");
            return true;
        }
    }
    if (by_id && family_id == GENL_FAMILY_NLCTRL) {
        generic_family_info(writer, request, GENL_FAMILY_NLCTRL, "nlctrl");
        return true;
    }
    if (by_id && family_id == GENL_FAMILY_ETHTOOL) {
        generic_family_info(writer, request, GENL_FAMILY_ETHTOOL, "ethtool");
        return true;
    }
    if (!by_name && !by_id && (request->flags & NLM_F_DUMP) == NLM_F_DUMP) {
        if (family)
            wireless_family_info(writer, request, family, true);
        generic_family_info(writer, request, GENL_FAMILY_NLCTRL, "nlctrl");
        generic_family_info(writer, request, GENL_FAMILY_ETHTOOL, "ethtool");
        begin(writer, request, NLMSG_DONE);
        int32_t status = 0;
        append(writer, &status, sizeof(status));
        finish(writer);
        return true;
    }
    error_reply(writer, request, 2); /* ENOENT */
    return true;
}

/* The unsolicited message rtnetlink sends its link group when an interface
 * comes, goes or changes carrier. Like Linux, a new or removed link reports
 * every flag as changed; a carrier change reports RUNNING and LOWER_UP. */
size_t net_link_message(struct netif *netif, enum net_link_event event,
                        void *bytes, size_t capacity) {
    struct writer writer = {.bytes = bytes, .capacity = capacity};
    struct nl_header notification = {0};
    link_info(&writer, &notification, netif,
              event == NET_LINK_REMOVED ? RTM_DELLINK : RTM_NEWLINK,
              event == NET_LINK_CHANGED ? 0x10040U : 0xffffffffU);
    return writer.failed ? 0 : writer.used;
}

int net_route_request(struct net_service *service, void *bytes, size_t capacity,
                      size_t request_size, uint32_t protocol, uint32_t port,
                      uint64_t wifi_token, uint32_t wifi_flags,
                      size_t *response_size) {
    (void)service;
    *response_size = 0;
    if (bytes == NULL || request_size < sizeof(struct nl_header) ||
        request_size > capacity)
        return AETHER_INVALID;
    uint8_t *requests = umalloc(request_size);
    if (requests == NULL)
        return AETHER_NO_MEMORY;
    memcpy(requests, bytes, request_size);
    struct writer writer = {.bytes = bytes, .capacity = capacity};
    for (size_t offset = 0; offset < request_size;) {
        if (request_size - offset < sizeof(struct nl_header)) {
            writer.failed = true;
            break;
        }
        struct nl_header request;
        memcpy(&request, requests + offset, sizeof(request));
        if (port != 0)
            request.pid = port;
        if (request.length < sizeof(request) ||
            request.length > request_size - offset ||
            (request.flags & NLM_F_REQUEST) == 0) {
            error_reply(&writer, &request, 22);
            break; /* EINVAL */
        }
        uint8_t family = request.length > sizeof(request)
                             ? requests[offset + sizeof(request)]
                             : 0;
        bool dump = (request.flags & NLM_F_DUMP) == NLM_F_DUMP;
        int32_t wanted = 0;
        if (request.type == RTM_GETLINK &&
            request.length >= sizeof(request) + sizeof(struct nl_link)) {
            struct nl_link query;
            memcpy(&query, requests + offset + sizeof(request), sizeof(query));
            wanted = query.index;
        }
        size_t before = writer.used;
        if (protocol == NETLINK_GENERIC) {
            if (request.type == AETHER_WIFI_FAMILY && wifi_token) {
                int result = net_wifi_request(wifi_token, port, wifi_flags,
                                              (void *)(requests + offset));
                if (result != AETHER_OK) {
                    ufree(requests);
                    return result;
                }
            } else if (!generic_family_request(
                           &writer, &request,
                           requests + offset + sizeof(request),
                           request.length - sizeof(request), wifi_token != 0))
                error_reply(&writer, &request, 95); /* EOPNOTSUPP */
            else if (!writer.failed && !dump && (request.flags & NLM_F_ACK) &&
                     ((const struct nl_header *)(writer.bytes + before))
                             ->type != NLMSG_ERROR)
                error_reply(&writer, &request, 0);
            if (writer.failed)
                break;
            size_t advance = aligned(request.length);
            if (advance > request_size - offset)
                break;
            offset += advance;
            continue;
        }
        if (request.type == RTM_GETRULE) {
            if (dump) {
                begin(&writer, &request, NLMSG_DONE);
                int32_t status = 0;
                append(&writer, &status, sizeof(status));
                finish(&writer);
            } else
                error_reply(&writer, &request, 2); /* ENOENT */
            if (writer.failed)
                break;
            size_t advance = aligned(request.length);
            if (advance > request_size - offset)
                break;
            offset += advance;
            continue;
        }
        bool link_mutation =
            request.type == RTM_NEWLINK || request.type == RTM_SETLINK;
        bool address_mutation =
            request.type == RTM_NEWADDR || request.type == RTM_DELADDR;
        bool route_mutation =
            request.type == RTM_NEWROUTE || request.type == RTM_DELROUTE;
        if (link_mutation || address_mutation || route_mutation) {
            const uint8_t *payload = requests + offset + sizeof(request);
            size_t payload_length = request.length - sizeof(request);
            int error =
                link_mutation
                    ? apply_link_request(payload, payload_length)
                    : (address_mutation
                           ? apply_address(&request, payload, payload_length)
                           : apply_route(&request, payload, payload_length));
            if (error == 0) {
                /* Clients distribute these sequence-zero messages to route
                   subscribers; acknowledgements retain the request sequence. */
                struct nl_header notification = request;
                notification.sequence = 0;
                notification.flags = 0;
                notification.pid = 0;
                if (link_mutation && payload_length >= sizeof(struct nl_link)) {
                    struct nl_link link;
                    memcpy(&link, payload, sizeof(link));
                    struct netif *netif = netif_by_index(link.index);
                    if (netif != NULL)
                        link_info(&writer, &notification, netif, RTM_NEWLINK,
                                  0);
                } else {
                    begin(&writer, &notification, request.type);
                    append(&writer, payload, payload_length);
                    finish(&writer);
                }
            }
            if (error != 0 || (request.flags & NLM_F_ACK) != 0)
                error_reply(&writer, &request, error);
        } else if (request.type != RTM_GETLINK && request.type != RTM_GETADDR &&
                   request.type != RTM_GETROUTE) {
            error_reply(&writer, &request, 95);
        } else if (family != 0 && family != 2 && family != 10 &&
                   request.type != RTM_GETLINK) {
            error_reply(&writer, &request, 97); /* EAFNOSUPPORT */
        } else {
            struct netif *netif;
            NETIF_FOREACH(netif) {
                if (!net_interface_visible(netif))
                    continue;
                if (wanted != 0 && wanted != netif_get_index(netif))
                    continue;
                if (request.type == RTM_GETLINK)
                    link_info(&writer, &request, netif, RTM_NEWLINK, 0);
                else if (request.type == RTM_GETADDR)
                    address_info(&writer, &request, netif, family);
                else
                    route_info(&writer, &request, netif, family);
            }
            if (dump) {
                begin(&writer, &request, NLMSG_DONE);
                int32_t status = 0;
                append(&writer, &status, sizeof(status));
                finish(&writer);
            } else if (writer.used == before)
                error_reply(&writer, &request, 19); /* ENODEV */
            else if ((request.flags & NLM_F_ACK) != 0)
                error_reply(&writer, &request, 0);
        }
        if (writer.failed)
            break;
        size_t advance = aligned(request.length);
        if (advance > request_size - offset)
            break;
        offset += advance;
    }
    ufree(requests);
    if (writer.failed)
        return AETHER_NO_SPACE;
    *response_size = writer.used;
    return AETHER_OK;
}
