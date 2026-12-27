#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <aether/block.h>
#include <aether/umalloc.h>
#include <block/blockserver/partition.h>

#define DISK_SECTORS UINT64_C(2097152)

static uint8_t head[PARTITION_SCAN_BYTES];
static uint64_t submitted_sector;
static block_device_complete pending;
static void *pending_context;

void *umalloc(size_t size) { return malloc(size); }
void *ucalloc(size_t count, size_t size) { return calloc(count, size); }
void ufree(void *pointer) { free(pointer); }
int aether_channel_send(aether_handle_t channel,
                        const struct aether_message *message) {
    (void)channel;
    (void)message;
    return AETHER_OK;
}

int block_device_ready(const struct block_device *device) {
    (void)device;
    return AETHER_OK;
}

int block_device_submit(struct block_device *device,
                        enum block_device_operation operation, uint64_t sector,
                        const void *data, uint32_t length, void *context,
                        block_device_complete complete) {
    (void)device;
    (void)operation;
    (void)data;
    (void)length;
    submitted_sector = sector;
    pending = complete;
    pending_context = context;
    return AETHER_OK;
}

static void put32(uint8_t *at, uint32_t value) {
    for (int i = 0; i < 4; ++i)
        at[i] = (uint8_t)(value >> (i * 8));
}

static void put64(uint8_t *at, uint64_t value) {
    put32(at, (uint32_t)value);
    put32(at + 4, (uint32_t)(value >> 32));
}

static uint32_t crc32(const uint8_t *bytes, size_t length) {
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (0U - (crc & 1U)));
    }
    return ~crc;
}

static void mbr_entry(int index, uint8_t type, uint32_t start, uint32_t size) {
    uint8_t *entry = head + 446 + index * 16;
    entry[4] = type;
    put32(entry + 8, start);
    put32(entry + 12, size);
}

static void signature(void) {
    head[510] = 0x55;
    head[511] = 0xaa;
}

/* A GPT with `block`-byte LBAs: the EFI system and a Linux partition. */
static void gpt(size_t block) {
    memset(head, 0, sizeof(head));
    signature();
    mbr_entry(0, 0xee, 1, 0xffffffff);
    uint8_t *header = head + block;
    uint8_t *table = head + 2 * block;
    uint64_t scale = block / 512;
    table[0] = 1;
    put64(table + 32, 2048 / scale);
    put64(table + 40, 264191 / scale);
    table[2 * 128] = 2;
    put64(table + 2 * 128 + 32, 264192 / scale);
    put64(table + 2 * 128 + 40, (DISK_SECTORS - 34) / scale);
    memcpy(header, "EFI PART", 8);
    put32(header + 12, 92);
    put64(header + 72, 2);
    put32(header + 80, 128);
    put32(header + 84, 128);
    put32(header + 88, crc32(table, 128 * 128));
    put32(header + 16, crc32(header, 92));
}

static size_t parse(struct partition_entry *entries) {
    return partition_parse(head, sizeof(head), DISK_SECTORS, entries,
                           (sizeof(head) / 128));
}

static void completed(void *context, int result, void *data, uint32_t length) {
    (void)data;
    (void)length;
    *(int *)context = result;
}

int main(void) {
    struct partition_entry entries[(sizeof(head) / 128)];

    /* The USB layout: an EFI partition and an ext2 one, in an MBR. */
    memset(head, 0, sizeof(head));
    signature();
    mbr_entry(0, 0x0c, 2048, 262144);
    mbr_entry(1, 0x83, 264192, 786432);
    assert(parse(entries) == 2);
    assert(entries[0].number == 1 && entries[0].start == 2048 &&
           entries[0].sectors == 262144);
    assert(entries[1].number == 2 && entries[1].start == 264192);

    /* Numbers follow the slots; extended partitions are skipped. */
    mbr_entry(0, 0x05, 2048, 262144);
    assert(parse(entries) == 1 && entries[0].number == 2);

    /* An entry past the disk or a bad boot flag means this is no table. */
    mbr_entry(0, 0x83, 2048, (uint32_t)DISK_SECTORS);
    assert(parse(entries) == 0);
    mbr_entry(0, 0, 0, 0);
    head[446 + 16] = 0x12;
    assert(parse(entries) == 0);

    /* A FAT superfloppy, like the boot image, and a blank disk. */
    memset(head, 0, sizeof(head));
    signature();
    head[0] = 0xeb;
    memcpy(head + 82, "FAT32   ", 8);
    mbr_entry(1, 0x83, 264192, 786432);
    assert(parse(entries) == 0);
    memset(head, 0, sizeof(head));
    assert(parse(entries) == 0);

    /* GPT with 512-byte and 4 KiB LBAs, counted in 512-byte sectors. */
    for (size_t block = 512; block <= 4096; block *= 8) {
        gpt(block);
        assert(parse(entries) == 2);
        assert(entries[0].number == 1 && entries[0].start == 2048 &&
               entries[0].sectors == 262144);
        assert(entries[1].number == 3 && entries[1].start == 264192);
        /* A table whose checksum is wrong is not read. */
        head[2 * block + 33] ^= 1;
        assert(parse(entries) == 0);
    }

    /* A partition reads its disk at its offset, under a derived identifier. */
    struct block_device disk = {.info = {.sectors = DISK_SECTORS,
                                         .max_transfer = 65536,
                                         .stable = true,
                                         .identifier = {1, 2, 3}}};
    struct block_device partition;
    struct partition_entry entry = {2, 264192, 786432};
    assert(partition_open(&partition, &disk, &entry) == AETHER_OK);
    uint8_t derived[16];
    aether_block_partition_identifier(derived, disk.info.identifier, 2);
    assert(memcmp(partition.info.identifier, derived, 16) == 0);
    assert(memcmp(derived, disk.info.identifier, 16) != 0);
    assert(partition.info.partition == 2 && partition.info.sectors == 786432);
    assert(partition.cache_limit == 0);
    int result = AETHER_BUSY;
    assert(partition.ops->submit(partition.state, BLOCK_DEVICE_READ, 8, NULL,
                                 4096, &result, completed) == AETHER_OK);
    assert(submitted_sector == 264192 + 8);
    assert(partition.ops->busy(partition.state));
    pending(pending_context, AETHER_OK, NULL, 4096);
    assert(result == AETHER_OK && !partition.ops->busy(partition.state));

    /* Once the disk is gone, the partition closes and late answers vanish. */
    result = AETHER_BUSY;
    assert(partition.ops->submit(partition.state, BLOCK_DEVICE_READ, 0, NULL,
                                 512, &result, completed) == AETHER_OK);
    partition_detach(&partition);
    assert(partition.ops->poll(partition.state) == AETHER_CLOSED);
    partition.ops->stop(partition.state);
    pending(pending_context, AETHER_CLOSED, NULL, 0);
    assert(result == AETHER_BUSY);

    puts("block partitions: MBR, GPT at 512 B and 4 KiB LBAs, FAT superfloppy, "
         "checksums, offsets and detach passed");
    return 0;
}
