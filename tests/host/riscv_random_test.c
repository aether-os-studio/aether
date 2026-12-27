#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <kernel/base.h>
#include <kernel/boot_info.h>
#include <aether/types.h>

/* Exercise the real backend with a coherent, deterministic fake MMIO device.
 * These bytes are a test fixture, never an OS entropy source. */
#define ARCH_PLATFORM_H
#define PAGE_SIZE UINT64_C(4096)
static uint64_t now;
static bool interrupts = true;
static void arch_barrier(void);
static void arch_relax(void) { now += UINT64_C(10000); }
static uint64_t arch_time_ns(void) { return now; }
static void *phys_to_virt(uint64_t physical) {
    return (void *)(uintptr_t)physical;
}
static uint64_t virt_to_phys(const void *address) { return (uintptr_t)address; }
static uint64_t arch_irq_save(void) {
    uint64_t flags = interrupts ? 2 : 0;
    interrupts = false;
    return flags;
}
static void arch_irq_restore(uint64_t flags) { interrupts = (flags & 2) != 0; }
/* The board this model stands for carries a generator, so the timing
 * source that covers the boards without one is not part of this build:
 * its own case builds that source. */
static int arch_timing_random_read(void *buffer, size_t length) {
    (void)buffer;
    (void)length;
    return AETHER_NOT_SUPPORTED;
}
#include "../../kernel/arch/riscv64/random.c"

static uint32_t registers[128];
static bool complete_requests;
static bool reject_features;
static unsigned int malformed;
static uint16_t observed;
static uint32_t short_length;
static size_t notifications;
static uint8_t serial;

void log_printf(enum log_level level, const char *format, ...) {
    (void)level;
    (void)format;
}

static void arch_barrier(void) {
    if (reject_features)
        registers[0x70 / 4] &= ~VIRTIO_FEATURES_OK;
    if (!complete_requests || registers[0x44 / 4] == 0 ||
        registers[0x70 / 4] != (VIRTIO_ACKNOWLEDGE | VIRTIO_DRIVER |
                                VIRTIO_FEATURES_OK | VIRTIO_DRIVER_OK) ||
        queue.available.index == observed)
        return;
    assert(queue.available.index == (uint16_t)(observed + 1U));
    assert(queue.descriptor.address == virt_to_phys((const void *)queue.bytes));
    assert(queue.descriptor.length > 0 &&
           queue.descriptor.length <= sizeof(queue.bytes));
    assert(queue.descriptor.flags == 2 && queue.available.ring[0] == 0);
    uint32_t length = MIN(short_length, queue.descriptor.length);
    for (uint32_t index = 0; index < length; ++index)
        queue.bytes[index] = ++serial;
    queue.used.id = malformed == 1 ? 1 : 0;
    queue.used.length = malformed == 2   ? 0
                        : malformed == 3 ? queue.descriptor.length + 1
                                         : length;
    observed = queue.available.index;
    queue.used.index = (uint16_t)(observed + (malformed == 4 ? 1U : 0U));
    ++notifications;
}

static void reset_model(void) {
    memset(registers, 0, sizeof(registers));
    memset(&queue, 0, sizeof(queue));
    memset(entropy, 0, sizeof(entropy));
    mmio = NULL;
    atomic_store(&lock.held, false);
    completed = 0;
    pending = failed = false;
    filled = 0;
    now = 0;
    interrupts = true;
    complete_requests = true;
    reject_features = false;
    malformed = 0;
    observed = 0;
    short_length = sizeof(queue.bytes);
    notifications = 0;
    serial = 0;
    registers[0] = UINT32_C(0x74726976);
    registers[1] = 2;
    registers[2] = 4;
    registers[0x10 / 4] = 1;
    registers[0x34 / 4] = 8;
}

static void initialize(void) {
    reset_model();
    assert(riscv_random_init((uintptr_t)registers));
    assert(registers[0x38 / 4] == 1);
    assert(registers[0x80 / 4] == (uint32_t)virt_to_phys(&queue.descriptor));
    assert(registers[0x90 / 4] == (uint32_t)virt_to_phys(&queue.available));
    assert(registers[0xa0 / 4] == (uint32_t)virt_to_phys(&queue.used));
}

int main(void) {
    uint8_t bytes[AETHER_INFO_RANDOM_MAX];
    reset_model();
    assert(arch_random_read(bytes, 16) == AETHER_NOT_SUPPORTED);
    registers[1] = 1;
    assert(!riscv_random_init((uintptr_t)registers));
    assert(arch_random_read(bytes, 16) == AETHER_NOT_SUPPORTED);
    reset_model();
    registers[0x10 / 4] = 0;
    assert(!riscv_random_init((uintptr_t)registers));
    reset_model();
    reject_features = true;
    assert(!riscv_random_init((uintptr_t)registers));
    reset_model();
    registers[0x34 / 4] = 0;
    assert(!riscv_random_init((uintptr_t)registers));

    initialize();
    assert(arch_random_read(bytes, 0) == AETHER_OK && notifications == 0);
    assert(arch_random_read(bytes, sizeof(bytes)) == AETHER_OK);
    for (size_t index = 0; index < sizeof(bytes); ++index) {
        assert(bytes[index] == (uint8_t)(index + 1));
        assert(queue.bytes[index] == 0 && entropy[index] == 0);
    }
    short_length = 17;
    assert(arch_random_read(bytes, sizeof(bytes)) == AETHER_OK);
    assert(notifications == 17);

    initialize();
    complete_requests = false;
    memset(bytes, 0xa5, sizeof(bytes));
    assert(arch_random_read(bytes, sizeof(bytes)) == AETHER_BUSY);
    assert(pending && notifications == 0 && now == RNG_TIMEOUT_NS);
    assert(queue.available.index == 1 && completed == 0 && interrupts);
    for (size_t index = 0; index < sizeof(bytes); ++index)
        assert(bytes[index] == 0xa5);
    assert(arch_random_read(bytes, 16) == AETHER_BUSY);
    assert(queue.available.index == 1 && notifications == 0);
    complete_requests = true;
    assert(arch_random_read(bytes, sizeof(bytes)) == AETHER_OK);
    assert(notifications == 1 && !pending && filled == 0);

    /* Preserve a short completion across retries; smaller concurrent reads
     * may consume buffered bytes while a later descriptor is still pending. */
    initialize();
    short_length = 32;
    assert(refill(now) == AETHER_OK && filled == 32);
    complete_requests = false;
    assert(arch_random_read(bytes, sizeof(bytes)) == AETHER_BUSY);
    assert(pending && filled == 32 && queue.descriptor.length == 224);
    assert(arch_random_read(bytes, 16) == AETHER_OK && filled == 16);
    complete_requests = true;
    assert(arch_random_read(bytes, sizeof(bytes)) == AETHER_OK);
    assert(!pending && filled == 0);

    initialize();
    atomic_store(&lock.held, true);
    assert(arch_random_read(bytes, 16) == AETHER_BUSY);
    assert(interrupts && notifications == 0);
    atomic_store(&lock.held, false);
    interrupts = false;
    assert(arch_random_read(bytes, 16) == AETHER_OK && !interrupts);

    for (unsigned int kind = 1; kind <= 4; ++kind) {
        initialize();
        malformed = kind;
        assert(arch_random_read(bytes, sizeof(bytes)) == AETHER_FAULT);
        assert(failed && arch_random_read(bytes, 16) == AETHER_NOT_SUPPORTED);
        assert(notifications == 1);
    }
    initialize();
    registers[0x70 / 4] |= VIRTIO_NEEDS_RESET;
    assert(arch_random_read(bytes, 16) == AETHER_FAULT);

    initialize();
    for (unsigned int round = 0; round < 65540; ++round)
        assert(arch_random_read(bytes, sizeof(bytes)) == AETHER_OK);
    assert(notifications == 65540 && completed == 4 && observed == 4);
    puts("riscv random: negotiation, short completion, timeout, ownership, "
         "faults and ring wrap passed");
    return 0;
}
