#ifndef AETHER_BLOCK_H
#define AETHER_BLOCK_H

#include <aether/ipc.h>
#include <stdbool.h>

#define AETHER_BLOCK_VERSION 0x424c0001U
#define AETHER_BLOCK_READONLY 1U
#define AETHER_BLOCK_CAN_FLUSH 2U
#define AETHER_BLOCK_IDENTIFIED 4U
#define AETHER_BLOCK_MAX_TRANSFER 65536U

enum aether_block_operation {
    AETHER_BLOCK_CONNECT = 1,
    AETHER_BLOCK_INFO,
    AETHER_BLOCK_READ,
    AETHER_BLOCK_WRITE,
    AETHER_BLOCK_FLUSH,
    AETHER_BLOCK_CLOSE
};

struct aether_block_control {
    uint32_t version;
    uint32_t operation;
    int32_t status;
    uint32_t flags;
    uint64_t sector;
    uint64_t length;
    uint64_t sectors;
    uint32_t max_transfer;
    uint32_t depth;
    uint8_t identifier[16];
};

int aether_block_connect(aether_handle_t endpoint, aether_handle_t reply,
                         uint64_t cookie);
int aether_block_request(aether_handle_t session, uint32_t operation,
                         uint64_t sector, aether_handle_t memory,
                         uint64_t offset, uint32_t length, uint64_t cookie);
int aether_block_decode(const struct aether_completion *completion,
                        struct aether_block_control *control);
void aether_block_name(char name[48], const char *kind,
                       const uint8_t identifier[16], bool stable);
/* A partition's identifier, derived from its disk's so clients can pair them.
 * CONNECT and INFO answers carry its number in `sector`; 0 is a disk. */
void aether_block_partition_identifier(uint8_t out[16], const uint8_t disk[16],
                                       uint32_t number);

#endif
