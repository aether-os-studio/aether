#include "port.h"

int socketpair(int domain, int type, int protocol, int ends[2]) {
    (void)domain;
    (void)type;
    (void)protocol;
    (void)ends;
    return port_error(ENOTSUP);
}
#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <netdb.h>
#include <net/if.h>
#include <resolv.h>
#include <limits.h>
#include <stdio.h>

int h_errno;
const struct in6_addr in6addr_any = {{0}};
const struct in6_addr in6addr_loopback = {
    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};

uint16_t htons(uint16_t value) { return __builtin_bswap16(value); }
uint16_t ntohs(uint16_t value) { return __builtin_bswap16(value); }
uint32_t htonl(uint32_t value) { return __builtin_bswap32(value); }
uint32_t ntohl(uint32_t value) { return __builtin_bswap32(value); }

static bool parse_ipv4(const char *text, uint8_t bytes[4]) {
    uint32_t value = 0;
    for (unsigned part = 0; part < 4; ++part) {
        unsigned octet = 0, digits = 0;
        if (*text < '0' || *text > '9')
            return false;
        while (*text >= '0' && *text <= '9') {
            if (++digits > 3)
                return false;
            octet = octet * 10 + (unsigned)(*text++ - '0');
            if (octet > 255)
                return false;
        }
        value = value << 8 | octet;
        if (part != 3) {
            if (*text++ != '.')
                return false;
        } else if (*text)
            return false;
    }
    bytes[0] = value >> 24;
    bytes[1] = value >> 16;
    bytes[2] = value >> 8;
    bytes[3] = value;
    return true;
}

static int hex_digit(char value) {
    if (value >= '0' && value <= '9')
        return value - '0';
    if (value >= 'a' && value <= 'f')
        return value - 'a' + 10;
    if (value >= 'A' && value <= 'F')
        return value - 'A' + 10;
    return -1;
}

static bool parse_ipv6(const char *text, uint8_t bytes[16]) {
    uint16_t words[8] = {0};
    size_t count = 0, gap = SIZE_MAX;
    if (text[0] == ':' && text[1] == ':')
        gap = 0, text += 2;
    while (*text) {
        if (*text == ':') {
            if (gap != SIZE_MAX || text[1] != ':')
                return false;
            gap = count;
            text += 2;
            continue;
        }
        if (count == 8)
            return false;
        unsigned digits = 0;
        while (*text && *text != ':') {
            int digit = hex_digit(*text++);
            if (digit < 0 || ++digits > 4)
                return false;
            words[count] = (uint16_t)((words[count] << 4) | (unsigned)digit);
        }
        if (!digits)
            return false;
        ++count;
        if (*text == ':' && !text[1])
            return false;
    }
    if (gap == SIZE_MAX ? count != 8 : count >= 8)
        return false;
    if (gap != SIZE_MAX) {
        size_t zeros = 8 - count;
        memmove(words + gap + zeros, words + gap,
                (count - gap) * sizeof(*words));
        memset(words + gap, 0, zeros * sizeof(*words));
    }
    for (size_t i = 0; i < 8; ++i)
        bytes[i * 2] = words[i] >> 8, bytes[i * 2 + 1] = words[i];
    return true;
}

int inet_pton(int family, const char *text, void *output) {
    uint8_t bytes[16];
    bool valid = family == AF_INET    ? parse_ipv4(text, bytes)
                 : family == AF_INET6 ? parse_ipv6(text, bytes)
                                      : false;
    if (valid)
        memcpy(output, bytes, family == AF_INET ? 4 : 16);
    else if (family != AF_INET && family != AF_INET6)
        errno = EAFNOSUPPORT;
    return valid;
}

const char *inet_ntop(int family, const void *input, char *output,
                      socklen_t size) {
    const uint8_t *bytes = input;
    int length;
    if (family == AF_INET)
        length = snprintf(output, size, "%u.%u.%u.%u", bytes[0], bytes[1],
                          bytes[2], bytes[3]);
    else if (family == AF_INET6)
        length = snprintf(
            output, size, "%x:%x:%x:%x:%x:%x:%x:%x", bytes[0] * 256U + bytes[1],
            bytes[2] * 256U + bytes[3], bytes[4] * 256U + bytes[5],
            bytes[6] * 256U + bytes[7], bytes[8] * 256U + bytes[9],
            bytes[10] * 256U + bytes[11], bytes[12] * 256U + bytes[13],
            bytes[14] * 256U + bytes[15]);
    else {
        errno = EAFNOSUPPORT;
        return NULL;
    }
    if (length < 0 || (size_t)length >= size) {
        errno = ENOSPC;
        return NULL;
    }
    return output;
}

in_addr_t inet_addr(const char *text) {
    struct in_addr address;
    return inet_pton(AF_INET, text, &address) ? address.s_addr : INADDR_NONE;
}
int inet_aton(const char *text, struct in_addr *address) {
    return inet_pton(AF_INET, text, address);
}
char *inet_ntoa(struct in_addr address) {
    static char output[INET_ADDRSTRLEN];
    return (char *)inet_ntop(AF_INET, &address, output, sizeof(output));
}

static int parse_port(const char *service, uint16_t *port) {
    unsigned value = 0;
    if (!service) {
        *port = 0;
        return 0;
    }
    for (const char *at = service; *at; ++at) {
        if (*at < '0' || *at > '9')
            return -1;
        value = value * 10 + (unsigned)(*at - '0');
        if (value > UINT16_MAX)
            return -1;
    }
    *port = htons((uint16_t)value);
    return 0;
}

int getaddrinfo(const char *host, const char *service,
                const struct addrinfo *hints, struct addrinfo **result) {
    if (!result)
        return EAI_FAIL;
    *result = NULL;
    int family = hints ? hints->ai_family : AF_UNSPEC;
    int type = hints ? hints->ai_socktype : 0;
    if (family != AF_UNSPEC && family != AF_INET && family != AF_INET6)
        return EAI_FAMILY;
    if (type && type != SOCK_STREAM && type != SOCK_DGRAM)
        return EAI_SOCKTYPE;
    uint16_t port;
    if (parse_port(service, &port))
        return EAI_SERVICE;
    struct aether_net_address local[2] = {0};
    struct aether_net_address *addresses = local;
    size_t count = 0;
    bool passive = hints && (hints->ai_flags & AI_PASSIVE);
    if (!host) {
        const int families[] = {AF_INET, AF_INET6};
        for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); ++i) {
            if (family && family != families[i])
                continue;
            local[count].family = (uint16_t)families[i];
            if (!passive) {
                if (families[i] == AF_INET)
                    local[count].bytes[0] = 127;
                local[count].bytes[families[i] == AF_INET ? 3 : 15] = 1;
            }
            ++count;
        }
    } else {
        const int families[] = {AF_INET, AF_INET6};
        for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); ++i) {
            if (family && family != families[i])
                continue;
            uint8_t bytes[16] = {0};
            bool numeric = inet_pton(families[i], host, bytes) == 1;
            bool localhost = strcmp(host, "localhost") == 0;
            if (!numeric && !localhost)
                continue;
            local[count].family = (uint16_t)families[i];
            if (localhost) {
                if (families[i] == AF_INET)
                    bytes[0] = 127;
                bytes[families[i] == AF_INET ? 3 : 15] = 1;
            }
            memcpy(local[count].bytes, bytes, families[i] == AF_INET ? 4 : 16);
            ++count;
        }
        if (count == 0) {
            if (hints && (hints->ai_flags & AI_NUMERICHOST))
                return EAI_NONAME;
            if (port_resolve_name(host, family, &addresses, &count)) {
                int error = errno;
                return error == ENOMEM                         ? EAI_MEMORY
                       : error == ETIMEDOUT || error == EAGAIN ? EAI_AGAIN
                                                               : EAI_NONAME;
            }
        }
    }
    struct addrinfo **tail = result;
    for (size_t i = 0; i < count; ++i) {
        int address_family = addresses[i].family;
        if (address_family != AF_INET && address_family != AF_INET6)
            continue;
        size_t length = address_family == AF_INET ? sizeof(struct sockaddr_in)
                                                  : sizeof(struct sockaddr_in6);
        struct addrinfo *entry = calloc(1, sizeof(*entry));
        if (!entry || !(entry->ai_addr = calloc(1, length))) {
            free(entry);
            free(addresses == local ? NULL : addresses);
            freeaddrinfo(*result);
            *result = NULL;
            return EAI_MEMORY;
        }
        entry->ai_flags = hints ? hints->ai_flags : 0;
        entry->ai_family = address_family;
        entry->ai_socktype = type;
        entry->ai_protocol = hints ? hints->ai_protocol : 0;
        entry->ai_addrlen = (socklen_t)length;
        if (address_family == AF_INET) {
            struct sockaddr_in *address = (void *)entry->ai_addr;
            address->sin_family = AF_INET;
            address->sin_port = port;
            memcpy(&address->sin_addr, addresses[i].bytes, 4);
        } else {
            struct sockaddr_in6 *address = (void *)entry->ai_addr;
            address->sin6_family = AF_INET6;
            address->sin6_port = port;
            memcpy(&address->sin6_addr, addresses[i].bytes, 16);
            address->sin6_scope_id = addresses[i].scope;
        }
        *tail = entry;
        tail = &entry->ai_next;
    }
    if (addresses != local)
        free(addresses);
    if (!*result)
        return EAI_NONAME;
    return 0;
}

void freeaddrinfo(struct addrinfo *entry) {
    while (entry) {
        struct addrinfo *next = entry->ai_next;
        free(entry->ai_addr);
        free(entry->ai_canonname);
        free(entry);
        entry = next;
    }
}

int getnameinfo(const struct sockaddr *address, socklen_t length, char *host,
                socklen_t host_size, char *service, socklen_t service_size,
                int flags) {
    if (flags & ~(NI_NUMERICHOST | NI_NUMERICSERV | NI_NAMEREQD))
        return EAI_BADFLAGS;
    const void *bytes;
    uint16_t port;
    if (address->sa_family == AF_INET && length >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *in = (const void *)address;
        bytes = &in->sin_addr;
        port = in->sin_port;
    } else if (address->sa_family == AF_INET6 &&
               length >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *in6 = (const void *)address;
        bytes = &in6->sin6_addr;
        port = in6->sin6_port;
    } else
        return EAI_FAMILY;
    if (host && (flags & NI_NAMEREQD)) {
        struct hostent *resolved = gethostbyaddr(
            bytes, address->sa_family == AF_INET ? 4 : 16, address->sa_family);
        if (!resolved)
            return errno == EAGAIN || errno == ETIMEDOUT ? EAI_AGAIN
                                                         : EAI_NONAME;
        size_t name_length = strlen(resolved->h_name) + 1;
        if (name_length > host_size)
            return EAI_FAIL;
        memcpy(host, resolved->h_name, name_length);
    } else if (host && !inet_ntop(address->sa_family, bytes, host, host_size))
        return EAI_FAIL;
    if (service && snprintf(service, service_size, "%u", ntohs(port)) < 0)
        return EAI_FAIL;
    return 0;
}

const char *gai_strerror(int status) {
    switch (status) {
    case 0:
        return "Success";
    case EAI_NONAME:
        return "Name or service not known";
    case EAI_AGAIN:
        return "Temporary name resolution failure";
    case EAI_MEMORY:
        return "Memory allocation failure";
    case EAI_FAMILY:
        return "Address family is not supported";
    case EAI_SERVICE:
        return "Service is not supported";
    default:
        return "Name resolution failed";
    }
}

int dn_expand(const unsigned char *message, const unsigned char *end,
              const unsigned char *encoded, char *name, int size) {
    if (!message || !end || !encoded || !name || size <= 0 || end < message ||
        encoded < message || encoded >= end) {
        errno = EINVAL;
        return -1;
    }
    const unsigned char *cursor = encoded;
    size_t message_length = (size_t)(end - message);
    size_t consumed = 0, output = 0, steps = 0;
    bool jumped = false;
    while (cursor < end && steps++ <= message_length) {
        unsigned label = *cursor++;
        if ((label & 0xc0U) == 0xc0U) {
            if (cursor >= end) {
                errno = EINVAL;
                return -1;
            }
            unsigned offset = ((label & 0x3fU) << 8) | *cursor++;
            if (offset >= message_length) {
                errno = EINVAL;
                return -1;
            }
            if (!jumped)
                consumed += 2;
            jumped = true;
            cursor = message + offset;
            continue;
        }
        if (label & 0xc0U) {
            errno = EINVAL;
            return -1;
        }
        if (label == 0) {
            if (!jumped)
                ++consumed;
            if (output == 0) {
                if (size < 2) {
                    errno = ENOSPC;
                    return -1;
                }
                name[output++] = '.';
            }
            name[output] = '\0';
            return (int)consumed;
        }
        size_t needed = output + label + (output ? 1U : 0U);
        if ((size_t)(end - cursor) < label || needed >= (size_t)size) {
            errno = needed >= (size_t)size ? ENOSPC : EINVAL;
            return -1;
        }
        if (!jumped)
            consumed += label + 1;
        if (output)
            name[output++] = '.';
        memcpy(name + output, cursor, label);
        output += label;
        cursor += label;
    }
    errno = EINVAL;
    return -1;
}

static void dns_write_u16(unsigned char *buffer, uint16_t value) {
    buffer[0] = (unsigned char)(value >> 8);
    buffer[1] = (unsigned char)value;
}

static int dns_encode_name(const char *name, unsigned char *output,
                           size_t capacity, size_t *length) {
    size_t input_length = strlen(name);
    if (!input_length || input_length > 255)
        return -1;
    size_t used = 0, start = 0;
    while (start < input_length) {
        size_t end = start;
        while (end < input_length && name[end] != '.')
            ++end;
        size_t label_length = end - start;
        if (!label_length) {
            if (end == input_length && start == input_length - 1)
                break;
            return -1;
        }
        if (label_length > 63 || used + label_length + 2 > capacity)
            return -1;
        output[used++] = (unsigned char)label_length;
        memcpy(output + used, name + start, label_length);
        used += label_length;
        start = end + 1;
    }
    if (used >= capacity)
        return -1;
    output[used++] = 0;
    *length = used;
    return 0;
}

int res_query(const char *name, int class, int type, unsigned char *answer,
              int size) {
    if (!name || !answer || size < 0 || class != C_IN || type <= 0 ||
        type > UINT16_MAX) {
        errno = EINVAL;
        h_errno = NO_RECOVERY;
        return -1;
    }
    size_t name_length = strlen(name);
    if (!name_length || name_length > 255) {
        errno = EINVAL;
        h_errno = NO_RECOVERY;
        return -1;
    }
    size_t encoded_capacity = name_length + 2;
    unsigned char *encoded_name = malloc(encoded_capacity);
    if (!encoded_name) {
        errno = ENOMEM;
        h_errno = TRY_AGAIN;
        return -1;
    }
    size_t encoded_length;
    if (dns_encode_name(name, encoded_name, encoded_capacity,
                        &encoded_length)) {
        free(encoded_name);
        errno = EINVAL;
        h_errno = NO_RECOVERY;
        return -1;
    }
    size_t query_length = 12 + encoded_length + 4;
    unsigned char *query = calloc(1, query_length);
    if (!query) {
        free(encoded_name);
        errno = ENOMEM;
        h_errno = TRY_AGAIN;
        return -1;
    }
    dns_write_u16(query, (uint16_t)aether_clock(AETHER_CLOCK_MONOTONIC));
    dns_write_u16(query + 2, 0x0100);
    dns_write_u16(query + 4, 1);
    memcpy(query + 12, encoded_name, encoded_length);
    dns_write_u16(query + 12 + encoded_length, (uint16_t)type);
    dns_write_u16(query + 14 + encoded_length, C_IN);
    free(encoded_name);
    size_t response_length = 0;
    int status = port_dns_query(query, query_length, answer, (size_t)size,
                                &response_length);
    free(query);
    if (status) {
        h_errno = errno == ETIMEDOUT || errno == EAGAIN ? TRY_AGAIN
                  : errno == ENOMEM                     ? NO_RECOVERY
                                                        : HOST_NOT_FOUND;
        return -1;
    }
    if (response_length < 12) {
        errno = EIO;
        h_errno = NO_RECOVERY;
        return -1;
    }
    unsigned flags = (unsigned)answer[2] << 8 | answer[3];
    if ((flags & 0x8000U) == 0 || (flags & 0x000fU) != 0) {
        errno = (flags & 0x000fU) == 3 ? ENOENT : EIO;
        h_errno = (flags & 0x000fU) == 3 ? HOST_NOT_FOUND : NO_RECOVERY;
        return -1;
    }
    h_errno = 0;
    return (int)response_length;
}

static int dns_ptr_answer(const unsigned char *message, size_t length,
                          char *hostname, size_t hostname_capacity) {
    if (length < 12 || (message[2] & 0x80U) == 0 ||
        (((unsigned)message[2] << 8 | message[3]) & 0x000fU))
        return -1;
    uint16_t questions = (uint16_t)((unsigned)message[4] << 8 | message[5]);
    uint16_t answers = (uint16_t)((unsigned)message[6] << 8 | message[7]);
    const unsigned char *end = message + length;
    const unsigned char *cursor = message + 12;
    char expanded[256];
    for (uint16_t i = 0; i < questions; ++i) {
        int consumed =
            dn_expand(message, end, cursor, expanded, sizeof(expanded));
        if (consumed < 0 || (size_t)(end - cursor) < (size_t)consumed + 4)
            return -1;
        cursor += consumed + 4;
    }
    for (uint16_t i = 0; i < answers; ++i) {
        int consumed =
            dn_expand(message, end, cursor, expanded, sizeof(expanded));
        if (consumed < 0 || (size_t)(end - cursor) < (size_t)consumed + 10)
            return -1;
        cursor += consumed;
        uint16_t type = (uint16_t)((unsigned)cursor[0] << 8 | cursor[1]);
        uint16_t class = (uint16_t)((unsigned)cursor[2] << 8 | cursor[3]);
        uint16_t data_length = (uint16_t)((unsigned)cursor[8] << 8 | cursor[9]);
        cursor += 10;
        if ((size_t)(end - cursor) < data_length)
            return -1;
        if (type == T_PTR && class == C_IN) {
            consumed =
                dn_expand(message, end, cursor, expanded, sizeof(expanded));
            if (consumed < 0 || (uint16_t)consumed > data_length)
                return -1;
            size_t name_length = strlen(expanded) + 1;
            if (name_length > hostname_capacity)
                return -1;
            memcpy(hostname, expanded, name_length);
            return 0;
        }
        cursor += data_length;
    }
    return -1;
}

int getifaddrs(struct ifaddrs **out) {
    if (!out)
        return port_error(EINVAL);
    *out = NULL;
    struct aether_net_interface *interfaces;
    size_t count;
    if (port_network_interfaces(&interfaces, &count))
        return -1;
    struct ifaddrs **tail = out;
    for (size_t i = 0; i < count; ++i) {
        struct aether_net_interface *interface = &interfaces[i];
        unsigned int flags =
            (interface->flags & AETHER_NET_INTERFACE_UP ? IFF_UP : 0) |
            (interface->flags & AETHER_NET_INTERFACE_LINK_UP ? IFF_RUNNING
                                                             : 0) |
            (interface->flags & AETHER_NET_INTERFACE_BROADCAST ? IFF_BROADCAST
                                                               : 0) |
            (interface->flags & AETHER_NET_INTERFACE_MULTICAST ? IFF_MULTICAST
                                                               : 0) |
            (interface->flags & AETHER_NET_INTERFACE_LOOPBACK ? IFF_LOOPBACK
                                                              : 0);
        bool has_ipv4 = interface->address != INADDR_ANY;
        bool has_ipv6 = false;
        for (size_t byte = 0; byte < sizeof(interface->address6); ++byte)
            has_ipv6 |= interface->address6[byte] != 0;
        for (unsigned version = 0; version < 2; ++version) {
            bool ipv4 = version == 0;
            if (ipv4 ? !has_ipv4 : !has_ipv6)
                continue;
            struct ifaddrs *entry = calloc(1, sizeof(*entry));
            size_t address_size =
                ipv4 ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
            if (!entry ||
                !(entry->ifa_name = malloc(strlen(interface->name) + 1)) ||
                !(entry->ifa_addr = calloc(1, address_size))) {
                free(entry ? entry->ifa_name : NULL);
                free(entry ? entry->ifa_addr : NULL);
                free(entry);
                freeifaddrs(*out);
                free(interfaces);
                return port_error(ENOMEM);
            }
            memcpy(entry->ifa_name, interface->name,
                   strlen(interface->name) + 1);
            entry->ifa_flags = flags;
            if (ipv4) {
                struct sockaddr_in *address =
                    (struct sockaddr_in *)entry->ifa_addr;
                address->sin_family = AF_INET;
                address->sin_addr.s_addr = interface->address;
                entry->ifa_netmask = calloc(1, sizeof(struct sockaddr_in));
                if (!entry->ifa_netmask) {
                    free(entry->ifa_name);
                    free(entry->ifa_addr);
                    free(entry);
                    freeifaddrs(*out);
                    free(interfaces);
                    return port_error(ENOMEM);
                }
                struct sockaddr_in *netmask =
                    (struct sockaddr_in *)entry->ifa_netmask;
                netmask->sin_family = AF_INET;
                netmask->sin_addr.s_addr = interface->netmask;
            } else {
                struct sockaddr_in6 *address =
                    (struct sockaddr_in6 *)entry->ifa_addr;
                address->sin6_family = AF_INET6;
                address->sin6_scope_id = interface->index;
                memcpy(&address->sin6_addr, interface->address6,
                       sizeof(interface->address6));
            }
            *tail = entry;
            tail = &entry->ifa_next;
        }
    }
    free(interfaces);
    return 0;
}

void freeifaddrs(struct ifaddrs *entry) {
    while (entry) {
        struct ifaddrs *next = entry->ifa_next;
        free(entry->ifa_name);
        free(entry->ifa_addr);
        free(entry->ifa_netmask);
        free(entry->ifa_ifu);
        free(entry->ifa_data);
        free(entry);
        entry = next;
    }
}

unsigned int if_nametoindex(const char *name) {
    if (!name) {
        errno = EINVAL;
        return 0;
    }
    struct aether_net_interface *interfaces;
    size_t count;
    if (port_network_interfaces(&interfaces, &count))
        return 0;
    unsigned int index = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!strcmp(name, interfaces[i].name)) {
            index = interfaces[i].index;
            break;
        }
    }
    free(interfaces);
    if (!index)
        errno = ENXIO;
    return index;
}

char *if_indextoname(unsigned int index, char *name) {
    if (!name || !index) {
        errno = EINVAL;
        return NULL;
    }
    struct aether_net_interface *interfaces;
    size_t count;
    if (port_network_interfaces(&interfaces, &count))
        return NULL;
    char *result = NULL;
    for (size_t i = 0; i < count; ++i) {
        if (interfaces[i].index == index) {
            memcpy(name, interfaces[i].name, sizeof(interfaces[i].name));
            name[sizeof(interfaces[i].name)] = '\0';
            result = name;
            break;
        }
    }
    free(interfaces);
    if (!result)
        errno = ENXIO;
    return result;
}

struct if_nameindex *if_nameindex(void) {
    struct aether_net_interface *interfaces;
    size_t count;
    if (port_network_interfaces(&interfaces, &count))
        return NULL;
    if (count > (SIZE_MAX / sizeof(struct if_nameindex)) - 1) {
        free(interfaces);
        errno = ENOMEM;
        return NULL;
    }
    struct if_nameindex *names = calloc(count + 1, sizeof(*names));
    if (!names) {
        free(interfaces);
        errno = ENOMEM;
        return NULL;
    }
    for (size_t i = 0; i < count; ++i) {
        names[i].if_name = malloc(strlen(interfaces[i].name) + 1);
        if (!names[i].if_name) {
            if_freenameindex(names);
            free(interfaces);
            errno = ENOMEM;
            return NULL;
        }
        memcpy(names[i].if_name, interfaces[i].name,
               strlen(interfaces[i].name) + 1);
        names[i].if_index = interfaces[i].index;
    }
    free(interfaces);
    return names;
}

void if_freenameindex(struct if_nameindex *names) {
    if (!names)
        return;
    for (struct if_nameindex *entry = names; entry->if_name; ++entry)
        free(entry->if_name);
    free(names);
}

struct hostent *gethostbyname(const char *name) {
    static struct hostent entry;
    static char stored_name[256];
    static char **addresses;
    static unsigned char *address_bytes;
    static char *aliases[] = {NULL};
    free(addresses);
    free(address_bytes);
    addresses = NULL;
    address_bytes = NULL;
    if (!name || strlen(name) >= sizeof(stored_name)) {
        errno = EINVAL;
        h_errno = NO_RECOVERY;
        return NULL;
    }
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
    struct addrinfo *resolved = NULL;
    int status = getaddrinfo(name, NULL, &hints, &resolved);
    if (status) {
        h_errno = status == EAI_AGAIN    ? TRY_AGAIN
                  : status == EAI_MEMORY ? NO_RECOVERY
                                         : HOST_NOT_FOUND;
        errno = status == EAI_AGAIN    ? EAGAIN
                : status == EAI_MEMORY ? ENOMEM
                                       : ENOENT;
        return NULL;
    }
    size_t count = 0;
    for (struct addrinfo *result = resolved; result; result = result->ai_next)
        if (result->ai_family == AF_INET)
            ++count;
    if (!count || count > SIZE_MAX / sizeof(*addresses) - 1 ||
        count > SIZE_MAX / sizeof(struct in_addr)) {
        freeaddrinfo(resolved);
        errno = count ? EOVERFLOW : ENOENT;
        h_errno = count ? NO_RECOVERY : HOST_NOT_FOUND;
        return NULL;
    }
    addresses = calloc(count + 1, sizeof(*addresses));
    address_bytes = malloc(count * sizeof(struct in_addr));
    if (!addresses || !address_bytes) {
        free(addresses);
        free(address_bytes);
        addresses = NULL;
        address_bytes = NULL;
        freeaddrinfo(resolved);
        errno = ENOMEM;
        h_errno = TRY_AGAIN;
        return NULL;
    }
    size_t index = 0;
    for (struct addrinfo *result = resolved; result; result = result->ai_next) {
        if (result->ai_family != AF_INET)
            continue;
        unsigned char *stored = address_bytes + index * sizeof(struct in_addr);
        memcpy(stored, &((struct sockaddr_in *)result->ai_addr)->sin_addr,
               sizeof(struct in_addr));
        addresses[index++] = (char *)stored;
    }
    memcpy(stored_name, name, strlen(name) + 1);
    freeaddrinfo(resolved);
    entry = (struct hostent){.h_name = stored_name,
                             .h_aliases = aliases,
                             .h_addrtype = AF_INET,
                             .h_length = sizeof(struct in_addr),
                             .h_addr_list = addresses};
    h_errno = 0;
    return &entry;
}

struct hostent *gethostbyaddr(const void *address, socklen_t length,
                              int family) {
    static struct hostent entry;
    static char hostname[256];
    static unsigned char stored_address[16];
    static char *aliases[] = {NULL};
    static char *addresses[] = {(char *)stored_address, NULL};
    if (!address || (family == AF_INET && length != 4) ||
        (family == AF_INET6 && length != 16) ||
        (family != AF_INET && family != AF_INET6)) {
        errno = EINVAL;
        h_errno = NO_RECOVERY;
        return NULL;
    }
    char query_name[80];
    size_t used = 0;
    if (family == AF_INET) {
        const unsigned char *bytes = address;
        int written =
            snprintf(query_name, sizeof(query_name), "%u.%u.%u.%u.in-addr.arpa",
                     bytes[3], bytes[2], bytes[1], bytes[0]);
        if (written < 0 || (size_t)written >= sizeof(query_name)) {
            errno = EINVAL;
            h_errno = NO_RECOVERY;
            return NULL;
        }
    } else {
        static const char digits[] = "0123456789abcdef";
        const unsigned char *bytes = address;
        for (size_t index = 0; index < 16; ++index) {
            unsigned char byte = bytes[15 - index];
            query_name[used++] = digits[byte & 0x0fU];
            query_name[used++] = '.';
            query_name[used++] = digits[byte >> 4];
            query_name[used++] = '.';
        }
        memcpy(query_name + used, "ip6.arpa", sizeof("ip6.arpa"));
    }
    unsigned char *response = malloc(AETHER_NET_TRANSFER_MAX);
    if (!response) {
        errno = ENOMEM;
        h_errno = TRY_AGAIN;
        return NULL;
    }
    int response_length =
        res_query(query_name, C_IN, T_PTR, response, AETHER_NET_TRANSFER_MAX);
    if (response_length < 0 || dns_ptr_answer(response, (size_t)response_length,
                                              hostname, sizeof(hostname))) {
        free(response);
        if (response_length >= 0) {
            errno = ENOENT;
            h_errno = HOST_NOT_FOUND;
        }
        return NULL;
    }
    free(response);
    memcpy(stored_address, address, length);
    entry = (struct hostent){.h_name = hostname,
                             .h_aliases = aliases,
                             .h_addrtype = family,
                             .h_length = (int)length,
                             .h_addr_list = addresses};
    h_errno = 0;
    return &entry;
}

struct servent *getservbyname(const char *name, const char *protocol) {
    (void)name;
    (void)protocol;
    errno = ENOENT;
    return NULL;
}

struct protoent *getprotobyname(const char *name) {
    (void)name;
    errno = ENOENT;
    return NULL;
}
