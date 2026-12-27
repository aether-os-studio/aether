#include <aether/block.h>

void aether_block_name(char name[AMBUS_NAME_SIZE], const char *kind,
                       const uint8_t identifier[16], bool stable) {
    size_t at = 0;
    const char *scope = stable ? "/id/" : "/volatile/";
    size_t suffix = stable ? sizeof("/id/") : sizeof("/volatile/");
    while (*kind) {
        if (at >= AMBUS_NAME_SIZE - suffix - 32) {
            name[0] = 0;
            return;
        }
        name[at++] = *kind++;
    }
    while (*scope != 0)
        name[at++] = *scope++;
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 16; ++i) {
        name[at++] = digits[identifier[i] >> 4];
        name[at++] = digits[identifier[i] & 15U];
    }
    name[at] = 0;
}

void aether_block_partition_identifier(uint8_t out[16], const uint8_t disk[16],
                                       uint32_t number) {
    uint64_t first = UINT64_C(0xcbf29ce484222325);
    uint64_t second = UINT64_C(0x6c62272e07bb0142);
    static const char tag[] = "partition";
    for (size_t i = 0; i < sizeof(tag) - 1; ++i) {
        first = (first ^ (uint8_t)tag[i]) * UINT64_C(0x100000001b3);
        second = (second ^ (uint8_t)tag[i]) * UINT64_C(0x9e3779b185ebca87);
    }
    for (size_t i = 0; i < 20; ++i) {
        uint8_t byte = i < 16 ? disk[i] : (uint8_t)(number >> ((i - 16) * 8));
        first = (first ^ byte) * UINT64_C(0x100000001b3);
        second = (second ^ byte) * UINT64_C(0x9e3779b185ebca87);
    }
    for (size_t i = 0; i < 8; ++i) {
        out[i] = (uint8_t)(first >> (i * 8));
        out[8 + i] = (uint8_t)(second >> (i * 8));
    }
}
