#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <kernel/base.h>

/* Exercise the timing entropy source directly, with a scripted stream of tick
 * residuals standing in for a board whose ticks land where they land. */
#define ARCH_PLATFORM_H
#define AETHER_ENTROPY_TIMING 1
#define PAGE_SIZE UINT64_C(4096)

static uint64_t now = UINT64_C(1000000);
static uint32_t residuals[8];
static uint64_t ticks;
static uint64_t harvests;
static unsigned int lines;
static bool interrupts = true;

static uint64_t arch_time_ns(void) { return now; }
static void arch_relax(void) {}
static void arch_timer_jitter(uint32_t pool[8], uint64_t *count) {
    for (size_t index = 0; index < 8; ++index)
        pool[index] = residuals[index];
    *count = ticks;
    ++harvests;
}
static uint64_t arch_irq_save(void) {
    uint64_t flags = interrupts ? 2 : 0;
    interrupts = false;
    return flags;
}
static void arch_irq_restore(uint64_t flags) { interrupts = (flags & 2) != 0; }
#include "../../kernel/arch/riscv64/timing_random.c"

void log_printf(enum log_level level, const char *format, ...) {
    (void)level;
    (void)format;
    ++lines;
}

static void reset_source(void) {
    memset(key, 0, sizeof(key));
    memset(block, 0, sizeof(block));
    offset = BLOCK_BYTES;
    blocks = 0;
    seeded = announced = false;
    atomic_store(&lock.held, false);
    memset(residuals, 0, sizeof(residuals));
    ticks = 0;
    harvests = 0;
    lines = 0;
    now = UINT64_C(1000000);
    interrupts = true;
}

int main(void) {
    uint8_t first[AETHER_INFO_RANDOM_MAX];
    uint8_t second[AETHER_INFO_RANDOM_MAX];
    uint8_t other[AETHER_INFO_RANDOM_MAX];
    const uint8_t zeros[sizeof(first)] = {0};

    reset_source();
    /* The requests a source is refused, and the one it is not asked to fill. */
    assert(arch_timing_random_read(first, 0) == AETHER_OK && harvests == 0);
    assert(arch_timing_random_read(NULL, 16) == AETHER_INVALID);
    assert(arch_timing_random_read(first, sizeof(first) + 1) == AETHER_INVALID);

    /* A request is answered a whole block at a time, and the pool is read for
     * every block rather than once for the request. */
    assert(arch_timing_random_read(first, sizeof(first)) == AETHER_OK);
    assert(harvests == 4 && blocks == 4);
    assert(memcmp(first, zeros, sizeof(first)) != 0);

    /* No answer repeats, and none of it is left behind in the buffer it was
     * handed out of. */
    assert(arch_timing_random_read(second, sizeof(second)) == AETHER_OK);
    assert(memcmp(first, second, sizeof(first)) != 0);
    for (size_t index = 0; index < sizeof(block); ++index)
        assert(block[index] == 0);
    assert(arch_timing_random_read(first, 1) == AETHER_OK);
    assert(arch_timing_random_read(second, 1) == AETHER_OK);
    assert(first[0] != second[0]);

    /* The pool is the whole input: the same machine state answers the same
     * way, and one residual that moved answers differently. */
    reset_source();
    residuals[0] = UINT32_C(0x12345678);
    ticks = 7;
    assert(arch_timing_random_read(first, sizeof(first)) == AETHER_OK);
    reset_source();
    residuals[0] = UINT32_C(0x12345678);
    ticks = 7;
    assert(arch_timing_random_read(other, sizeof(other)) == AETHER_OK);
    assert(memcmp(first, other, sizeof(first)) == 0);
    reset_source();
    residuals[0] = UINT32_C(0x12345679);
    ticks = 7;
    assert(arch_timing_random_read(other, sizeof(other)) == AETHER_OK);
    assert(memcmp(first, other, sizeof(first)) != 0);
    reset_source();
    residuals[0] = UINT32_C(0x12345678);
    ticks = 8;
    assert(arch_timing_random_read(other, sizeof(other)) == AETHER_OK);
    assert(memcmp(first, other, sizeof(first)) != 0);

    /* What the source is, said once, and the boot time said with it. */
    reset_source();
    assert(arch_timing_random_read(first, 16) == AETHER_OK && lines == 1);
    assert(arch_timing_random_read(second, 16) == AETHER_OK && lines == 1);
    reset_source();
    residuals[0] = UINT32_C(0x12345678);
    assert(arch_timing_random_read(first, sizeof(first)) == AETHER_OK);
    reset_source();
    now = UINT64_C(2000000);
    residuals[0] = UINT32_C(0x12345678);
    assert(arch_timing_random_read(second, sizeof(second)) == AETHER_OK);
    assert(memcmp(first, second, sizeof(first)) != 0);

    /* A request that arrives while the source is busy is told so rather than
     * handed a half-written block, and the interrupt state it found is the
     * state it leaves. */
    reset_source();
    atomic_store(&lock.held, true);
    assert(arch_timing_random_read(first, 16) == AETHER_BUSY);
    assert(interrupts && harvests == 0 && lines == 0);
    atomic_store(&lock.held, false);
    interrupts = false;
    assert(arch_timing_random_read(second, 16) == AETHER_OK && !interrupts);
    puts("riscv entropy: bounds, pooling, rekeying, busy and interrupt state "
         "passed");
    return 0;
}
