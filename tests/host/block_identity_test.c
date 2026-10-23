#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <block/blockserver/device.h>

static unsigned char disk[4096];
static block_device_complete completion;
static void *caller;
static unsigned int random_value;

int block_device_submit(struct block_device *device,
                        enum block_device_operation operation, uint64_t sector,
                        const void *data, uint32_t length, void *context,
                        block_device_complete complete) {
    (void)device;
    assert(operation == BLOCK_DEVICE_READ && sector == 0 && data == NULL &&
           length == 4096);
    assert(completion == NULL);
    completion = complete;
    caller = context;
    return AETHER_OK;
}

int64_t aether_get_kernel_info(uint64_t kind, uint64_t offset, void *data,
                               uint64_t length) {
    assert(kind == AETHER_INFO_RANDOM && offset == 0 && length == 16);
    memset(data, ++random_value, (size_t)length);
    return (int64_t)length;
}

static struct block_device identify(void) {
    struct block_device device = {.info = {.sectors = 8}};
    struct block_identity identity = {0};
    assert(block_device_identify(&identity, &device) == AETHER_BUSY);
    assert(block_device_identify(&identity, &device) == AETHER_BUSY);
    block_device_complete done = completion;
    completion = NULL;
    done(caller, AETHER_OK, disk, sizeof(disk));
    assert(block_device_identify(&identity, &device) == AETHER_OK);
    return device;
}

static void put32(unsigned char *bytes, uint32_t value) {
    for (size_t i = 0; i < 4; ++i)
        bytes[i] = (unsigned char)(value >> (i * 8));
}

int main(void) {
    struct block_device first = identify(), second = identify();
    assert(!first.info.stable && !second.info.stable);
    assert(memcmp(first.info.identifier, second.info.identifier, 16) != 0);
    disk[1080] = 0x53;
    disk[1081] = 0xef;
    memset(disk + 1128, 0x31, 16);
    first = identify();
    second = identify();
    assert(first.info.stable &&
           memcmp(first.info.identifier, second.info.identifier, 16) == 0);
    disk[1128]++;
    second = identify();
    assert(memcmp(first.info.identifier, second.info.identifier, 16) != 0);
    memset(disk, 0, sizeof(disk));
    unsigned char *gpt = disk + 512;
    memcpy(gpt, "EFI PART", 8);
    put32(gpt + 12, 92);
    memset(gpt + 56, 0x54, 16);
    first = identify();
    assert(!first.info.stable);
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < 92; ++i) {
        crc ^= gpt[i];
        for (size_t bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (0U - (crc & 1U)));
    }
    put32(gpt + 16, ~crc);
    first = identify();
    assert(first.info.stable);
    second = identify();
    assert(memcmp(first.info.identifier, second.info.identifier, 16) == 0);
    block_device_identifier(&second, "scsi-device-id", gpt + 56, 16);
    assert(memcmp(first.info.identifier, second.info.identifier, 16) != 0);
    puts("block identity: metadata validation, domains, stable reconnect and "
         "anonymous isolation passed");
    return 0;
}
