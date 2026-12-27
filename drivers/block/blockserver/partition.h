#ifndef AETHER_BLOCK_PARTITION_H
#define AETHER_BLOCK_PARTITION_H

#include "device.h"

/* Enough for an MBR, or a GPT of 128 entries with 4 KiB LBAs. */
#define PARTITION_SCAN_BYTES 32768U

struct partition_entry {
    uint32_t number;
    uint64_t start, sectors; /* In 512-byte sectors. */
};

/* Pass a null entries pointer to count the required slots.
 * Read the partitions from the start of a disk; none for an unpartitioned one.
 * GPT wins over MBR; a FAT boot sector is a filesystem, not a table. */
size_t partition_parse(const uint8_t *head, size_t length, uint64_t sectors,
                       struct partition_entry *entries, size_t limit);

/* A block device for `entry` on `disk`; detach it before the disk goes. */
int partition_open(struct block_device *device, struct block_device *disk,
                   const struct partition_entry *entry);
/* The disk is going away: requests still out complete into nothing. */
void partition_detach(struct block_device *device);

#endif
