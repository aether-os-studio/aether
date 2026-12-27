#ifndef AETHER_BLOCK_H
#define AETHER_BLOCK_H

#include <aether/ambus.h>
#include <aether/libdevice.h>

#define BLOCK_PROTOCOL UINT32_C(0x424c0002)
#define BLOCK_FETCH UINT64_C(1)
#define BLOCK_COMMIT UINT64_C(2)
#define BLOCK_BARRIER UINT64_C(4)
#define BLOCK_STABLE_ID UINT64_C(8)
#define BLOCK_SECTOR_BYTES 512U
#define BLOCK_DATA 1U

enum block_method {
    BLOCK_GEOMETRY = DEVICE_FIRST_METHOD,
    BLOCK_FETCH_SECTORS,
    BLOCK_COMMIT_SECTORS,
    BLOCK_SYNC
};

struct block_session {
    struct device_session device;
    struct device_lane *window;
    uint64_t sectors;
    uint32_t max_transfer, partition, index;
    uint8_t identifier[16];
};

/* Control addresses absolute sectors. A transaction gives the driver
 * exclusive use of the specified region until completion. */
int block_connect(struct block_session *session, aether_handle_t bus,
                  const char *name, uint64_t required);
int block_transfer(struct block_session *session, enum block_method method,
                   uint64_t sector, uint32_t offset, uint32_t bytes);
void aether_block_name(char name[AMBUS_NAME_SIZE], const char *kind,
                       const uint8_t identifier[16], bool stable);
void aether_block_partition_identifier(uint8_t out[16], const uint8_t disk[16],
                                       uint32_t number);
#endif
