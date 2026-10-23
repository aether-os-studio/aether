#include "device.h"
#include <aether/string.h>

void block_device_identifier(struct block_device *device, const char *scope,
                             const void *data, size_t length) {
    const uint8_t *bytes = data;
    uint64_t first = UINT64_C(0xcbf29ce484222325);
    uint64_t second = UINT64_C(0x6c62272e07bb0142);
    while (*scope != 0) {
        first = (first ^ (uint8_t)*scope) * UINT64_C(0x100000001b3);
        second = (second ^ (uint8_t)*scope++) * UINT64_C(0x9e3779b185ebca87);
    }
    first = (first ^ length) * UINT64_C(0x100000001b3);
    second = (second ^ length) * UINT64_C(0x9e3779b185ebca87);
    for (size_t i = 0; i < length; ++i) {
        first = (first ^ bytes[i]) * UINT64_C(0x100000001b3);
        second =
            (second ^ bytes[length - i - 1U]) * UINT64_C(0x9e3779b185ebca87);
    }
    for (size_t i = 0; i < 8; ++i) {
        device->info.identifier[i] = (uint8_t)(first >> (i * 8U));
        device->info.identifier[8U + i] = (uint8_t)(second >> (i * 8U));
    }
    device->info.stable = true;
}

static bool nonzero(const uint8_t *bytes, size_t length) {
    uint8_t combined = 0;
    for (size_t i = 0; i < length; ++i)
        combined |= bytes[i];
    return combined != 0;
}

static uint32_t le32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
           (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static uint32_t gpt_crc(const uint8_t *bytes, size_t length) {
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < length; ++i) {
        crc ^= i >= 16 && i < 20 ? 0 : bytes[i];
        for (size_t bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (0U - (crc & 1U)));
    }
    return ~crc;
}

static void identified(void *context, int result, void *data, uint32_t length) {
    struct block_identity *identity = context;
    struct block_device *device = identity->device;
    const uint8_t *bytes = data;
    identity->pending = false;
    identity->done = true;
    identity->result = result;
    if (result != AETHER_OK || length < 2048)
        return;
    const uint8_t *gpt = bytes + 512;
    uint32_t size = le32(gpt + 12);
    if (memcmp(gpt, "EFI PART", 8) == 0 && size >= 92 && size <= 512 &&
        le32(gpt + 16) == gpt_crc(gpt, size) && nonzero(gpt + 56, 16))
        block_device_identifier(device, "gpt-disk-guid", gpt + 56, 16);
    else if (bytes[1080] == 0x53 && bytes[1081] == 0xef &&
             nonzero(bytes + 1128, 16))
        block_device_identifier(device, "ext2-volume-uuid", bytes + 1128, 16);
}

int block_device_identify(struct block_identity *identity,
                          struct block_device *device) {
    if (device->info.stable)
        return AETHER_OK;
    if (identity->pending)
        return AETHER_BUSY;
    if (!identity->done) {
        identity->device = device;
        identity->pending = true;
        int result = block_device_submit(device, BLOCK_DEVICE_READ, 0, NULL,
                                         device->info.sectors >= 8 ? 4096 : 512,
                                         identity, identified);
        if (result == AETHER_OK)
            return AETHER_BUSY;
        identity->pending = false;
        return result;
    }
    if (identity->result != AETHER_OK)
        return identity->result;
    if (device->info.stable)
        return AETHER_OK;
    int64_t result =
        aether_get_kernel_info(AETHER_INFO_RANDOM, 0, device->info.identifier,
                               sizeof(device->info.identifier));
    return result == sizeof(device->info.identifier) ? AETHER_OK
           : result < 0                              ? (int)result
                                                     : AETHER_FAULT;
}
