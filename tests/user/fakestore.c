/* A store that leaves and comes back: one queue answers for a block device and
 * the filesystem on it, so a reader sees both go away and both return. */

#include <aether/ambus.h>
#include <aether/block.h>
#include <aether/boot.h>
#include <aether/fs.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

#define SECTORS UINT64_C(2048)
#define AWAY_TIME INT64_C(6000000000)
/* The store's own root, which every walk over it starts from. */
#define ROOT_INODE UINT64_C(2)
#define STORE_SESSIONS 16U
#define SLOW_TIME INT64_C(1000000000)

static aether_handle_t queue, mapping, channel;
/* What each session answers on: the channel its client handed over with the
 * connect, which is where every answer but the connect itself goes. */
static aether_handle_t block_reply, fs_reply;
static aether_handle_t fs_replies[STORE_SESSIONS], fs_channels[STORE_SESSIONS];
static int64_t slow_until;
static struct aether_completion slow_completion;
static struct aether_fs_control slow_control;
static aether_handle_t slow_reply;
/* Whether the message's endpoint was kept as one of the two above: a session's
 * channel outlives the call that brought it. */
static bool keeping_reply;
static const struct aether_queue_header *header;

/* The ends every name answers on, made once and again each time the store
 * returns from being away. */
static bool open_ends(void) {
    int64_t made = aether_queue_create(16);
    if (made < 0)
        return false;
    queue = (aether_handle_t)made;
    made = aether_queue_map(queue, 0, 0);
    if (made < 0)
        return false;
    mapping = (uintptr_t)made;
    header = (const struct aether_queue_header *)mapping;
    made = aether_channel_create(queue);
    if (made < 0)
        return false;
    channel = (aether_handle_t)made;
    return true;
}

static void answer(const struct aether_completion *completion,
                   aether_handle_t endpoint, const void *control, size_t length,
                   aether_handle_t capability, uint32_t rights) {
    struct aether_message message = {.capability = capability,
                                     .cookie = completion->cookie,
                                     .rights = rights,
                                     .control_length = (uint32_t)length};
    memcpy(message.control, control, length);
    (void)aether_channel_send(endpoint, &message);
}

static void connect(const struct aether_completion *completion,
                    aether_handle_t endpoint, bool block) {
    size_t slot = 0;
    if (!block) {
        while (slot < STORE_SESSIONS && fs_replies[slot] != 0)
            ++slot;
        if (slot == STORE_SESSIONS)
            return;
    }
    int64_t made = aether_channel_create_tagged(queue, block ? 0 : slot + 1);
    aether_handle_t session = made < 0 ? 0 : (aether_handle_t)made;
    if (session != 0) {
        if (block)
            block_reply = endpoint;
        else {
            fs_replies[slot] = endpoint;
            fs_channels[slot] = session;
        }
        keeping_reply = true;
    }
    if (session == 0) {
        if (block) {
            struct aether_block_control error = {
                .version = AETHER_BLOCK_VERSION,
                .operation = AETHER_BLOCK_CONNECT,
                .status = AETHER_NO_MEMORY};
            answer(completion, endpoint, &error, sizeof(error), 0, 0);
        } else {
            struct aether_fs_control error = {.version = AETHER_FS_VERSION,
                                              .operation = AETHER_FS_CONNECT,
                                              .status = AETHER_NO_MEMORY};
            answer(completion, endpoint, &error, sizeof(error), 0, 0);
        }
        return;
    }
    if (block) {
        struct aether_block_control opened = {.version = AETHER_BLOCK_VERSION,
                                              .operation = AETHER_BLOCK_CONNECT,
                                              .flags = AETHER_BLOCK_IDENTIFIED,
                                              .identifier = {0x42},
                                              .sectors = SECTORS,
                                              .max_transfer =
                                                  AETHER_BLOCK_MAX_TRANSFER,
                                              .depth = 1};
        answer(completion, endpoint, &opened, sizeof(opened), session,
               AMBUS_CHANNEL_RIGHTS);
    } else {
        struct aether_fs_control opened = {.version = AETHER_FS_VERSION,
                                           .operation = AETHER_FS_CONNECT,
                                           .flags = AETHER_FS_WRITABLE};
        answer(completion, endpoint, &opened, sizeof(opened), session,
               AMBUS_CHANNEL_RIGHTS);
    }
}

/* The one thing the store answers for: its own root is a directory, so a path
 * through it can be walked into the buffer the caller lent. */
static void answer_root(const struct aether_completion *completion,
                        aether_handle_t memory, struct aether_fs_control *fs) {
    size_t size = (sizeof(struct aether_fs_stat) + 4095U) & ~(size_t)4095U;
    int64_t mapped = aether_map_any(0, memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapped < 0) {
        fs->status = (int32_t)mapped;
        fs->length = 0;
    } else {
        struct aether_fs_stat *stat =
            (struct aether_fs_stat *)(uintptr_t)mapped;
        *stat = (struct aether_fs_stat){
            .inode = ROOT_INODE, .mode = 0040755, .links = 2};
        fs->status = AETHER_OK;
        fs->length = (uint32_t)sizeof(struct aether_fs_stat);
    }
    answer(completion, fs_reply, fs, sizeof(*fs), 0, 0);
    if (mapped >= 0)
        (void)aether_unmap(0, (uint64_t)mapped, size);
}

static bool named(aether_handle_t memory, const char *name) {
    int64_t mapped = aether_map_any(0, memory, 0, 4096, AETHER_PROT_READ);
    if (mapped < 0)
        return false;
    const char *bytes = (const void *)(uintptr_t)mapped;
    size_t length = strlen(name);
    bool matches = memcmp(bytes, name, length) == 0;
    (void)aether_unmap(0, (uint64_t)mapped, 4096);
    return matches;
}

static int register_store(aether_handle_t bus) {
    const uint8_t identifier[16] = {0x42};
    char name[AMBUS_NAME_SIZE];
    int result = ambus_register(bus, channel, "block/0", 1);
    if (result != AETHER_OK)
        return result;
    aether_block_name(name, "block", identifier, true);
    result = ambus_register(bus, channel, name, 2);
    if (result != AETHER_OK)
        return result;
    aether_block_name(name, "fs", identifier, true);
    return ambus_register(bus, channel, name, 3);
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap->version != AETHER_BOOT_VERSION || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    if (!open_ends())
        return AETHER_LIMIT;
    if (register_store(bootstrap->endpoint) != AETHER_OK)
        return AETHER_FAULT;
    const char up[] = "fakestore: the device and its filesystem are up";
    (void)aether_log_print(AETHER_LOG_INFO, up, sizeof(up) - 1);
    int64_t back_at = 0;
    for (;;) {
        if (slow_until != 0 &&
            aether_clock(AETHER_CLOCK_MONOTONIC) >= slow_until) {
            slow_control.status = AETHER_NOT_FOUND;
            slow_control.length = 0;
            answer(&slow_completion, slow_reply, &slow_control,
                   sizeof(slow_control), 0, 0);
            slow_until = 0;
        }
        if (back_at != 0) {
            int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
            if (now < back_at) {
                (void)aether_wait_queues(NULL, 0, (uint64_t)back_at);
                continue;
            }
            if (!open_ends() ||
                register_store(bootstrap->endpoint) != AETHER_OK)
                return AETHER_FAULT;
            back_at = 0;
            const char again[] = "fakestore: the store is back";
            (void)aether_log_print(AETHER_LOG_INFO, again, sizeof(again) - 1);
            continue;
        }
        struct aether_completion completion;
        aether_handle_t capability = 0;
        int result =
            aether_queue_receive(queue, header, &completion, &capability);
        if (result == AETHER_BUSY) {
            (void)aether_wait_queues(
                NULL, 0,
                (uint64_t)(aether_clock(AETHER_CLOCK_MONOTONIC) +
                           INT64_C(100000000)));
            continue;
        }
        if (result != AETHER_OK)
            return result;
        struct aether_block_control block;
        struct aether_fs_control fs;
        bool block_control =
            aether_block_decode(&completion, &block) == AETHER_OK;
        bool fs_control = aether_fs_decode(&completion, &fs) == AETHER_OK;
        bool leaving = false;
        keeping_reply = false;
        if (block_control && block.operation == AETHER_BLOCK_CONNECT)
            connect(&completion, capability, true);
        else if (fs_control && fs.operation == AETHER_FS_CONNECT)
            connect(&completion, capability, false);
        else if (fs_control && completion.tag > 0 &&
                 completion.tag <= STORE_SESSIONS) {
            fs_reply = fs_replies[completion.tag - 1];
            /* No file to give, and an answer all the same, so a reader can
             * tell a service that is away from one with nothing. */
            leaving = fs.operation == AETHER_FS_CREATE;
            if (fs.operation == AETHER_FS_LOOKUP && capability != 0 &&
                named(capability, "slow")) {
                slow_until = aether_clock(AETHER_CLOCK_MONOTONIC) + SLOW_TIME;
                slow_completion = completion;
                slow_control = fs;
                slow_reply = fs_reply;
            } else if ((fs.operation == AETHER_FS_STAT &&
                        fs.inode == ROOT_INODE) ||
                       (fs.operation == AETHER_FS_LOOKUP && slow_until != 0 &&
                        capability != 0 && named(capability, "pending")))
                answer_root(&completion, capability, &fs);
            else {
                fs.status = AETHER_NOT_FOUND;
                fs.length = 0;
                answer(&completion, fs_reply, &fs, sizeof(fs), 0, 0);
            }
        }
        if (capability != 0 && !keeping_reply)
            (void)aether_destroy_handle(capability);
        if (leaving) {
            (void)aether_destroy_handle(channel);
            (void)aether_destroy_handle(queue);
            if (block_reply != 0)
                (void)aether_destroy_handle(block_reply);
            for (size_t index = 0; index < STORE_SESSIONS; ++index) {
                if (fs_replies[index] != 0)
                    (void)aether_destroy_handle(fs_replies[index]);
                if (fs_channels[index] != 0)
                    (void)aether_destroy_handle(fs_channels[index]);
                fs_replies[index] = fs_channels[index] = 0;
            }
            block_reply = fs_reply = 0;
            back_at = aether_clock(AETHER_CLOCK_MONOTONIC) + AWAY_TIME;
            const char gone[] = "fakestore: the store is gone";
            (void)aether_log_print(AETHER_LOG_INFO, gone, sizeof(gone) - 1);
        }
    }
}
