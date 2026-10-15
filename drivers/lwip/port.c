#include <aether/lwip.h>
#include <lwip/init.h>
#include <lwip/ip_addr.h>
#include <aether/syscall.h>
#include <aether/string.h>
#include <limits.h>

static uint64_t isn_key[2];

void *memmove(void *destination, const void *source, size_t length) {
    uint8_t *out = destination;
    const uint8_t *in = source;
    if ((uintptr_t)out <= (uintptr_t)in) {
        for (size_t index = 0; index < length; ++index)
            out[index] = in[index];
    } else {
        while (length != 0) {
            --length;
            out[length] = in[length];
        }
    }
    return destination;
}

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

/* RFC 6528: a secret-keyed connection tuple plus a clock advancing every 4 us.
 */
uint32_t aether_lwip_isn(const ip_addr_t *local, uint16_t local_port,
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
    return (uint32_t)(v0 ^ v1 ^ v2 ^ v3) +
           (uint32_t)((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) /
                      UINT64_C(4000));
}

int aether_lwip_init(void) {
    if (aether_get_kernel_info(AETHER_INFO_RANDOM, 0, isn_key,
                               sizeof(isn_key)) != sizeof(isn_key))
        return AETHER_NOT_SUPPORTED;
    lwip_init();
    return AETHER_OK;
}
