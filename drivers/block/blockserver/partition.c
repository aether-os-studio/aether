#include "partition.h"
#include <aether/block.h>
#include <aether/string.h>
#include <aether/umalloc.h>

static uint32_t le32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
           (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static uint64_t le64(const uint8_t *bytes) {
    return (uint64_t)le32(bytes) | (uint64_t)le32(bytes + 4) << 32;
}

/* CRC-32 as GPT uses it, with `skip` bytes at `hole` read as zero. */
static uint32_t crc32(const uint8_t *bytes, size_t length, size_t hole,
                      size_t skip) {
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < length; ++i) {
        crc ^= i >= hole && i < hole + skip ? 0 : bytes[i];
        for (size_t bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (0U - (crc & 1U)));
    }
    return ~crc;
}

static bool add(struct partition_entry *entries, size_t *count, size_t limit,
                uint32_t number, uint64_t start, uint64_t length,
                uint64_t sectors) {
    if (length == 0 || start == 0 || start >= sectors ||
        length > sectors - start)
        return false;
    if (!entries)
        ++*count;
    else if (*count < limit)
        entries[(*count)++] = (struct partition_entry){number, start, length};
    return true;
}

static size_t parse_gpt(const uint8_t *head, size_t length, uint64_t sectors,
                        size_t block, struct partition_entry *entries,
                        size_t limit) {
    if (length < 2 * block)
        return 0;
    const uint8_t *header = head + block;
    uint32_t size = le32(header + 12);
    if (memcmp(header, "EFI PART", 8) != 0 || size < 92 || size > block ||
        le32(header + 16) != crc32(header, size, 16, 4))
        return 0;
    uint64_t table = le64(header + 72);
    uint32_t count = le32(header + 80);
    uint32_t stride = le32(header + 84);
    uint64_t scale = block / 512U;
    if (stride < 128 || stride % 8 != 0 || count == 0 || table == 0 ||
        table > length / block)
        return 0;
    uint64_t bytes = (uint64_t)count * stride;
    /* The table must be read whole for its checksum to say anything. */
    if (bytes > length - table * block ||
        le32(header + 88) != crc32(head + table * block, bytes, 0, 0))
        return 0;
    size_t found = 0;
    for (uint32_t index = 0; index < count; ++index) {
        const uint8_t *entry = head + table * block + (uint64_t)index * stride;
        static const uint8_t unused[16];
        if (memcmp(entry, unused, 16) == 0)
            continue;
        uint64_t first = le64(entry + 32), last = le64(entry + 40);
        if (last < first || first > UINT64_MAX / scale ||
            last - first >= UINT64_MAX / scale)
            continue;
        (void)add(entries, &found, limit, index + 1, first * scale,
                  (last - first + 1) * scale, sectors);
    }
    return found;
}

size_t partition_parse(const uint8_t *head, size_t length, uint64_t sectors,
                       struct partition_entry *entries, size_t limit) {
    if (length < 512 || head[510] != 0x55 || head[511] != 0xaa)
        return 0;
    /* A FAT volume's boot sector also ends in 55 aa. */
    if ((head[0] == 0xeb || head[0] == 0xe9) &&
        (memcmp(head + 54, "FAT", 3) == 0 || memcmp(head + 82, "FAT", 3) == 0))
        return 0;
    bool protective = false;
    for (size_t index = 0; index < 4; ++index) {
        const uint8_t *entry = head + 446 + index * 16;
        if (entry[0] != 0 && entry[0] != 0x80)
            return 0;
        protective |= entry[4] == 0xee;
    }
    if (protective) {
        size_t found = parse_gpt(head, length, sectors, 512, entries, limit);
        return found != 0
                   ? found
                   : parse_gpt(head, length, sectors, 4096, entries, limit);
    }
    size_t found = 0;
    for (size_t index = 0; index < 4; ++index) {
        const uint8_t *entry = head + 446 + index * 16;
        uint8_t type = entry[4];
        /* Extended partitions hold logical ones, which are not read yet. */
        if (type == 0 || type == 0x05 || type == 0x0f || type == 0x85)
            continue;
        if (!add(entries, &found, limit, (uint32_t)index + 1, le32(entry + 8),
                 le32(entry + 12), sectors))
            return 0;
    }
    return found;
}

struct partition_request {
    struct partition_request *next;
    struct partition *owner;
    void *context;
    block_device_complete complete;
};

struct partition {
    struct block_device *disk;
    uint64_t start;
    struct partition_request *requests;
};

static void forwarded(void *context, int result, void *data, uint32_t length) {
    struct partition_request *request = context;
    struct partition *partition = request->owner;
    if (partition != NULL) {
        struct partition_request **link = &partition->requests;
        while (*link != request)
            link = &(*link)->next;
        *link = request->next;
        request->complete(request->context, result, data, length);
    }
    ufree(request);
}

static int ready(const void *state) {
    const struct partition *partition = state;
    return partition->disk == NULL ? AETHER_CLOSED
                                   : block_device_ready(partition->disk);
}

static int submit(void *state, enum block_device_operation operation,
                  uint64_t sector, const void *data, uint32_t length,
                  void *context, block_device_complete complete) {
    struct partition *partition = state;
    if (partition->disk == NULL)
        return AETHER_CLOSED;
    struct partition_request *request = umalloc(sizeof(*request));
    if (request == NULL)
        return AETHER_NO_MEMORY;
    *request = (struct partition_request){partition->requests, partition,
                                          context, complete};
    partition->requests = request;
    int result = block_device_submit(
        partition->disk, operation,
        operation == BLOCK_DEVICE_FLUSH ? 0 : partition->start + sector, data,
        length, request, forwarded);
    if (result != AETHER_OK) {
        partition->requests = request->next;
        ufree(request);
    }
    return result;
}

static int poll(void *state) {
    const struct partition *partition = state;
    return partition->disk == NULL || partition->disk->failed ? AETHER_CLOSED
                                                              : AETHER_OK;
}

static bool busy(const void *state) {
    return ((const struct partition *)state)->requests != NULL;
}

static void stop(void *state) {
    struct partition *partition = state;
    for (struct partition_request *request = partition->requests;
         request != NULL; request = request->next)
        request->owner = NULL;
    ufree(partition);
}

static const struct block_device_ops partition_ops = {
    .ready = ready, .submit = submit, .poll = poll, .busy = busy, .stop = stop};

int partition_open(struct block_device *device, struct block_device *disk,
                   const struct partition_entry *entry) {
    struct partition *partition = ucalloc(1, sizeof(*partition));
    if (partition == NULL)
        return AETHER_NO_MEMORY;
    partition->disk = disk;
    partition->start = entry->start;
    memset(device, 0, sizeof(*device));
    device->ops = &partition_ops;
    device->state = partition;
    device->info =
        (struct block_device_info){.sectors = entry->sectors,
                                   .max_transfer = disk->info.max_transfer,
                                   .readonly = disk->info.readonly,
                                   .flush = disk->info.flush,
                                   .stable = disk->info.stable,
                                   .partition = entry->number};
    aether_block_partition_identifier(device->info.identifier,
                                      disk->info.identifier, entry->number);
    /* The disk caches; a second copy here would only double the memory. */
    device->cache_limit = 0;
    return AETHER_OK;
}

void partition_detach(struct block_device *device) {
    if (device->ops == &partition_ops)
        ((struct partition *)device->state)->disk = NULL;
}
