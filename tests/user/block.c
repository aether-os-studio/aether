#include <aether/ambus.h>
#include <aether/block.h>
#include <aether/boot.h>
#include <aether/syscall.h>

/* The kernel hands out addresses from half the user limit upwards, so a fixed
 * one has to stay below that: a 32-bit port's limit is a gigabyte. */
#define BUFFER_ADDRESS UINT64_C(0x10000000)

static aether_handle_t queue;
static const struct aether_queue_header *mapping;
static uint64_t next_cookie = 1;

static int receive(uint64_t cookie, struct aether_block_control *control,
                   aether_handle_t *capability) {
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(6000000000);
    for (;;) {
        struct aether_completion completion;
        int result =
            aether_queue_receive(queue, mapping, &completion, capability);
        if (result == AETHER_OK) {
            if (completion.cookie != cookie)
                return AETHER_INVALID;
            result = aether_block_decode(&completion, control);
            return result == AETHER_OK ? control->status : result;
        }
        if (result != AETHER_BUSY ||
            aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return result;
        (void)aether_queue_wait(queue, mapping, (uint64_t)deadline);
    }
}

static int request(aether_handle_t session, uint32_t operation, uint64_t sector,
                   aether_handle_t memory, uint32_t length) {
    uint64_t cookie = ++next_cookie;
    int result = aether_block_request(session, operation, sector, memory, 0,
                                      length, cookie);
    if (result != AETHER_OK)
        return result;
    struct aether_block_control control;
    aether_handle_t capability;
    result = receive(cookie, &control, &capability);
    if (result == AETHER_OK && (capability != 0 || control.length != length ||
                                control.operation != operation))
        result = AETHER_INVALID;
    return result;
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    int64_t endpoint =
        ambus_resolve(bootstrap->endpoint, "block/0", UINT64_C(5000000000));
    if (endpoint < 0)
        return (int)endpoint;
    int64_t handle = aether_queue_create(32);
    if (handle < 0)
        return (int)handle;
    queue = (uint64_t)handle;
    /* The reply queue is private to this program, so the kernel picks where
     * it goes and the mapping is what every queue call is handed. */
    int64_t address = aether_queue_map(queue, 0, 0);
    if (address < 0)
        return (int)address;
    mapping = (const struct aether_queue_header *)(uintptr_t)address;
    int result = AETHER_OK;
    int64_t reply = aether_channel_create(queue);
    if (reply < 0)
        return (int)reply;
    result =
        aether_block_connect((uint64_t)endpoint, (uint64_t)reply, next_cookie);
    if (result != AETHER_OK)
        return result;
    struct aether_block_control control;
    aether_handle_t session;
    result = receive(next_cookie, &control, &session);
    if (result != AETHER_OK || session == 0 || control.sectors < 256 ||
        (control.flags & AETHER_BLOCK_CAN_FLUSH) == 0)
        return result != AETHER_OK ? result : AETHER_INVALID;
    handle = aether_memory_create(AETHER_BLOCK_MAX_TRANSFER,
                                  AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (handle < 0)
        return (int)handle;
    aether_handle_t memory = (uint64_t)handle;
    result = aether_map_fixed(0, BUFFER_ADDRESS, memory, 0,
                              AETHER_BLOCK_MAX_TRANSFER,
                              AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (result != AETHER_OK)
        return result;
    uint8_t *buffer = (void *)BUFFER_ADDRESS;
    for (unsigned int round = 0; round < 70; ++round) {
        for (unsigned int index = 0; index < AETHER_BLOCK_MAX_TRANSFER; ++index)
            buffer[index] = (uint8_t)(index * 17U + round);
        result = request(session, AETHER_BLOCK_WRITE, 128, memory,
                         AETHER_BLOCK_MAX_TRANSFER);
        if (result != AETHER_OK)
            return result;
        for (unsigned int index = 0; index < AETHER_BLOCK_MAX_TRANSFER; ++index)
            buffer[index] = 0;
        result = request(session, AETHER_BLOCK_READ, 128, memory,
                         AETHER_BLOCK_MAX_TRANSFER);
        if (result != AETHER_OK)
            return result;
        for (unsigned int index = 0; index < AETHER_BLOCK_MAX_TRANSFER;
             ++index) {
            if (buffer[index] != (uint8_t)(index * 17U + round))
                return AETHER_FAULT;
        }
    }
    result = request(session, AETHER_BLOCK_READ, control.sectors, memory, 512);
    if (result != AETHER_INVALID)
        return AETHER_FAULT;
    result = request(session, AETHER_BLOCK_FLUSH, 0, 0, 0);
    if (result != AETHER_OK)
        return result;
    result = request(session, AETHER_BLOCK_CLOSE, 0, 0, 0);
    if (result != AETHER_OK)
        return result;
    const char success[] = "block: read/write/flush and ring wrap passed";
    (void)aether_log_print(AETHER_LOG_INFO, success, sizeof(success) - 1);
    return AETHER_OK;
}
