#include <arch/platform.h>
#include <aether/info.h>
#include <aether/types.h>
#include <kernel/base.h>
#include <kernel/log.h>
#include <kernel/spinlock.h>

#if AETHER_ENTROPY_TIMING

/* A board with no generator of its own still owes `AETHER_INFO_RANDOM` an
 * answer, so what such a board cannot predict stands in for what it cannot
 * generate: the residuals of its own timer, which `arch_timer_jitter` folds,
 * and the timebase read while a request is served. ChaCha20 stretches them,
 * and every block is rekeyed with a fresh pool, so no answer repeats and none
 * can be derived from the answer before it. It is a best-effort source, and
 * the log says so where a reader of the boot log finds it. */

#define POOL_WORDS 8U
#define BLOCK_WORDS 16U
#define BLOCK_BYTES (BLOCK_WORDS * 4U)

static uint32_t key[POOL_WORDS];
static uint8_t block[BLOCK_BYTES];
static size_t offset = BLOCK_BYTES;
static uint64_t blocks;
static bool seeded;
static bool announced;
static struct spinlock lock;

static uint32_t rotate(uint32_t value, unsigned int shift) {
    return (value << shift) | (value >> (32U - shift));
}

/* The ChaCha quarter-round, applied to four words of one block. */
static void quarter(uint32_t *state, unsigned int a, unsigned int b,
                    unsigned int c, unsigned int d) {
    state[a] += state[b];
    state[d] ^= state[a];
    state[d] = rotate(state[d], 16);
    state[c] += state[d];
    state[b] ^= state[c];
    state[b] = rotate(state[b], 12);
    state[a] += state[b];
    state[d] ^= state[a];
    state[d] = rotate(state[d], 8);
    state[c] += state[d];
    state[b] ^= state[c];
    state[b] = rotate(state[b], 7);
}

/* Fold what the machine cannot predict into the key: how late its ticks
 * landed, and how long it has been running. */
static void harvest(void) {
    uint32_t pool[POOL_WORDS];
    uint64_t ticks = 0;
    arch_timer_jitter(pool, &ticks);
    if (!seeded) {
        uint64_t started = arch_time_ns();
        key[0] ^= (uint32_t)started;
        key[1] ^= (uint32_t)(started >> 32);
        seeded = true;
    }
    for (size_t index = 0; index < POOL_WORDS; ++index)
        key[index] ^= pool[index] + (uint32_t)ticks + (uint32_t)blocks;
}

static void generate(void) {
    uint32_t state[BLOCK_WORDS], input[BLOCK_WORDS];
    harvest();
    state[0] = UINT32_C(0x61707865);
    state[1] = UINT32_C(0x3320646e);
    state[2] = UINT32_C(0x79622d32);
    state[3] = UINT32_C(0x6b206574);
    for (size_t index = 0; index < POOL_WORDS; ++index)
        state[4U + index] = key[index];
    state[12] = (uint32_t)blocks;
    state[13] = (uint32_t)(blocks >> 32);
    state[14] = 0;
    state[15] = 0;
    for (size_t index = 0; index < BLOCK_WORDS; ++index)
        input[index] = state[index];
    for (unsigned int round = 0; round < 10U; ++round) {
        quarter(state, 0, 4, 8, 12);
        quarter(state, 1, 5, 9, 13);
        quarter(state, 2, 6, 10, 14);
        quarter(state, 3, 7, 11, 15);
        quarter(state, 0, 5, 10, 15);
        quarter(state, 1, 6, 11, 12);
        quarter(state, 2, 7, 8, 13);
        quarter(state, 3, 4, 9, 14);
    }
    for (size_t index = 0; index < BLOCK_WORDS; ++index) {
        state[index] += input[index];
        /* Every machine this runs on is little-endian. */
        for (unsigned int byte = 0; byte < 4U; ++byte)
            block[index * 4U + byte] = (uint8_t)(state[index] >> (8U * byte));
        key[index % POOL_WORDS] ^= state[index];
    }
    ++blocks;
    offset = 0;
}

int arch_timing_random_read(void *buffer, size_t length) {
    if (length == 0)
        return AETHER_OK;
    if (buffer == NULL || length > AETHER_INFO_RANDOM_MAX)
        return AETHER_INVALID;
    uint64_t flags = arch_irq_save();
    if (atomic_exchange_explicit(&lock.held, true, memory_order_acquire)) {
        arch_irq_restore(flags);
        return AETHER_BUSY;
    }
    if (!announced) {
        announced = true;
        log_printf(LOG_WARN, "entropy: CPU timing source (no generator)");
    }
    uint8_t *bytes = buffer;
    for (size_t index = 0; index < length; ++index) {
        if (offset == BLOCK_BYTES)
            generate();
        bytes[index] = block[offset];
        block[offset++] = 0;
    }
    atomic_store_explicit(&lock.held, false, memory_order_release);
    arch_irq_restore(flags);
    return AETHER_OK;
}

#else

/* The board has a generator, so a device backend answers and this one is not
 * built in; the call is here so that the backend has one way to fall back. */
int arch_timing_random_read(void *buffer, size_t length) {
    (void)buffer;
    (void)length;
    return AETHER_NOT_SUPPORTED;
}

#endif
