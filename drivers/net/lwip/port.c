#include <aether/lwip.h>
#include <lwip/init.h>
#include <lwip/ip_addr.h>
#include <lwip/priv/tcp_priv.h>
#include <aether/hashmap.h>
#include <aether/umalloc.h>
#include <aether/syscall.h>
#include <aether/string.h>
#include <limits.h>

static uint64_t isn_key[2];

int strncmp(const char *left, const char *right, size_t length) {
    for (size_t index = 0; index < length; ++index) {
        unsigned char a = (unsigned char)left[index],
                      b = (unsigned char)right[index];
        if (a != b || a == 0)
            return (int)a - (int)b;
    }
    return 0;
}

int strcmp(const char *left, const char *right) {
    while (*left != 0 && *left == *right) {
        ++left;
        ++right;
    }
    return (int)(unsigned char)*left - (int)(unsigned char)*right;
}

void aether_lwip_assert(const char *message, const char *file, unsigned line) {
    (void)file;
    (void)line;
    aether_log_panic(message, strlen(message));
    for (;;)
        (void)aether_yield();
}

uint32_t aether_lwip_random(void) {
    uint32_t value;
    if (aether_get_kernel_info(AETHER_INFO_RANDOM, 0, &value, sizeof(value)) !=
        sizeof(value))
        aether_lwip_assert("net: entropy source failed", __FILE__, __LINE__);
    return value;
}

uint32_t sys_now(void) {
    return (uint32_t)((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) /
                      UINT64_C(1000000));
}

/* netif_name_to_index only needs nonnegative decimal interface suffixes. */
int atoi(const char *text) {
    unsigned value = 0;
    while (*text >= '0' && *text <= '9') {
        unsigned digit = (unsigned)(*text++ - '0');
        if (value > ((unsigned)INT_MAX - digit) / 10U)
            return INT_MAX;
        value = value * 10U + digit;
    }
    return (int)value;
}

static uint64_t rotate(uint64_t value, unsigned shift) {
    return (value << shift) | (value >> (64U - shift));
}
#define SIPROUND()                                                             \
    do {                                                                       \
        v0 += v1;                                                              \
        v1 = rotate(v1, 13);                                                   \
        v1 ^= v0;                                                              \
        v0 = rotate(v0, 32);                                                   \
        v2 += v3;                                                              \
        v3 = rotate(v3, 16);                                                   \
        v3 ^= v2;                                                              \
        v0 += v3;                                                              \
        v3 = rotate(v3, 21);                                                   \
        v3 ^= v0;                                                              \
        v2 += v1;                                                              \
        v1 = rotate(v1, 17);                                                   \
        v1 ^= v2;                                                              \
        v2 = rotate(v2, 32);                                                   \
    } while (0)

static uint64_t tuple_hash(const ip_addr_t *local, uint16_t local_port,
                           const ip_addr_t *remote, uint16_t remote_port) {
    uint8_t tuple[40] = {0};
    size_t address_size = IP_IS_V6(local) ? 16U : 4U;
    memcpy(tuple, &local->u_addr, address_size);
    memcpy(tuple + 16, &remote->u_addr, address_size);
    memcpy(tuple + 32, &local_port, sizeof(local_port));
    memcpy(tuple + 34, &remote_port, sizeof(remote_port));
    tuple[36] = IP_GET_TYPE(local);
    uint64_t v0 = UINT64_C(0x736f6d6570736575) ^ isn_key[0];
    uint64_t v1 = UINT64_C(0x646f72616e646f6d) ^ isn_key[1];
    uint64_t v2 = UINT64_C(0x6c7967656e657261) ^ isn_key[0];
    uint64_t v3 = UINT64_C(0x7465646279746573) ^ isn_key[1];
    for (size_t index = 0; index < sizeof(tuple); index += 8) {
        uint64_t word = 0;
        for (unsigned byte = 0; byte < 8; ++byte)
            word |= (uint64_t)tuple[index + byte] << (byte * 8U);
        v3 ^= word;
        SIPROUND();
        SIPROUND();
        v0 ^= word;
    }
    uint64_t last = (uint64_t)sizeof(tuple) << 56;
    v3 ^= last;
    SIPROUND();
    SIPROUND();
    v0 ^= last;
    v2 ^= 0xff;
    SIPROUND();
    SIPROUND();
    SIPROUND();
    SIPROUND();
    return v0 ^ v1 ^ v2 ^ v3;
}

/* RFC 6528: a secret-keyed tuple plus a clock advancing every 4 us. */
uint32_t aether_lwip_isn(const ip_addr_t *local, uint16_t local_port,
                         const ip_addr_t *remote, uint16_t remote_port) {
    return (uint32_t)tuple_hash(local, local_port, remote, remote_port) +
           (uint32_t)((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) /
                      UINT64_C(4000));
}

struct tcp_index_entry {
    struct tcp_index_entry *next;
    struct tcp_pcb *pcb;
    struct tcp_pcb **list, *previous, *successor;
    uint64_t hash;
    uint16_t port;
    bool connected;
};
static struct uhashmap tcp_entries, tcp_tuples, tcp_ports;
static bool tcp_index_valid = true;

static void index_unlink(struct tcp_index_entry *entry) {
    if (entry->list == NULL)
        return;
    struct tcp_index_entry *previous =
        uhashmap_get(&tcp_entries, (uintptr_t)entry->previous);
    if (previous != NULL)
        previous->successor = entry->successor;
    struct tcp_index_entry *next =
        uhashmap_get(&tcp_entries, (uintptr_t)entry->successor);
    if (next != NULL)
        next->previous = entry->previous;
    entry->list = NULL;
}

bool aether_lwip_tcp_unlink(void *list, void *pcb) {
    struct tcp_index_entry *entry = uhashmap_get(&tcp_entries, (uintptr_t)pcb);
    if (entry == NULL || entry->list != list)
        return false;
    if (entry->previous != NULL)
        entry->previous->next = entry->successor;
    else
        *entry->list = entry->successor;
    entry->pcb->next = NULL;
    index_unlink(entry);
    return true;
}

void aether_lwip_tcp_remove(void *pcb) {
    struct tcp_index_entry *entry =
        uhashmap_remove(&tcp_entries, (uintptr_t)pcb);
    if (entry == NULL)
        return;
    index_unlink(entry);
    uintptr_t count = (uintptr_t)uhashmap_get(&tcp_ports, entry->port);
    if (count == 1)
        (void)uhashmap_remove(&tcp_ports, entry->port);
    else
        (void)uhashmap_put(&tcp_ports, entry->port, (void *)(count - 1));
    if (entry->connected) {
        struct tcp_index_entry *head = uhashmap_get(&tcp_tuples, entry->hash);
        struct tcp_index_entry **link = &head;
        while (*link != entry)
            link = &(*link)->next;
        *link = entry->next;
        if (head != NULL)
            (void)uhashmap_put(&tcp_tuples, entry->hash, head);
        else
            (void)uhashmap_remove(&tcp_tuples, entry->hash);
    }
    ufree(entry);
    if (tcp_entries.count == 0) {
        uhashmap_destroy(&tcp_entries);
        uhashmap_destroy(&tcp_tuples);
        uhashmap_destroy(&tcp_ports);
    }
}

void aether_lwip_tcp_register(void *list, void *value) {
    struct tcp_pcb *pcb = value;
    aether_lwip_tcp_remove(pcb);
    if (!tcp_index_valid)
        return;
    struct tcp_index_entry *entry = umalloc(sizeof(*entry));
    if (entry == NULL ||
        !uhashmap_reserve(&tcp_entries, tcp_entries.count + 1) ||
        !uhashmap_reserve(&tcp_ports, tcp_ports.count + 1) ||
        !uhashmap_reserve(&tcp_tuples, tcp_tuples.count + 1)) {
        ufree(entry);
        for (size_t index = 0; index < tcp_entries.capacity; ++index)
            ufree(tcp_entries.entries[index].value);
        uhashmap_destroy(&tcp_entries);
        uhashmap_destroy(&tcp_tuples);
        uhashmap_destroy(&tcp_ports);
        /* Keep lwIP's list path until the service restarts after allocation
         * failure. */
        tcp_index_valid = false;
        return;
    }
    *entry = (struct tcp_index_entry){.pcb = pcb,
                                      .port = pcb->local_port,
                                      .list = list,
                                      .successor = pcb->next,
                                      .connected = list == &tcp_active_pcbs ||
                                                   list == &tcp_tw_pcbs};
    struct tcp_index_entry *next =
        uhashmap_get(&tcp_entries, (uintptr_t)entry->successor);
    if (next != NULL)
        next->previous = pcb;
    if (entry->connected) {
        entry->hash = tuple_hash(&pcb->local_ip, pcb->local_port,
                                 &pcb->remote_ip, pcb->remote_port);
        entry->next = uhashmap_get(&tcp_tuples, entry->hash);
        (void)uhashmap_put(&tcp_tuples, entry->hash, entry);
    }
    uintptr_t count = (uintptr_t)uhashmap_get(&tcp_ports, entry->port);
    (void)uhashmap_put(&tcp_ports, entry->port, (void *)(count + 1));
    (void)uhashmap_put(&tcp_entries, (uintptr_t)pcb, entry);
}

int aether_lwip_tcp_port_used(uint16_t port) {
    return tcp_index_valid ? uhashmap_get(&tcp_ports, port) != NULL : -1;
}

bool aether_lwip_tcp_lookup(const ip_addr_t *local, uint16_t local_port,
                            const ip_addr_t *remote, uint16_t remote_port,
                            uint8_t netif, bool time_wait,
                            struct tcp_pcb **found) {
    if (!tcp_index_valid)
        return false;
    uint64_t hash = tuple_hash(local, local_port, remote, remote_port);
    *found = NULL;
    for (struct tcp_index_entry *entry = uhashmap_get(&tcp_tuples, hash);
         entry != NULL; entry = entry->next) {
        struct tcp_pcb *pcb = entry->pcb;
        if (entry->list != (time_wait ? &tcp_tw_pcbs : &tcp_active_pcbs) ||
            (pcb->state == TIME_WAIT) != time_wait ||
            (pcb->netif_idx != NETIF_NO_INDEX && pcb->netif_idx != netif))
            continue;
        if (pcb->local_port == local_port && pcb->remote_port == remote_port &&
            ip_addr_eq(&pcb->local_ip, local) &&
            ip_addr_eq(&pcb->remote_ip, remote)) {
            *found = pcb;
            break;
        }
    }
    return true;
}

int aether_lwip_init(void) {
    if (aether_get_kernel_info(AETHER_INFO_RANDOM, 0, isn_key,
                               sizeof(isn_key)) != sizeof(isn_key))
        return AETHER_NOT_SUPPORTED;
    lwip_init();
    return AETHER_OK;
}
