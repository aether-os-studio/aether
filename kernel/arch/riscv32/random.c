#include <arch/device.h>
#include <aether/info.h>
#include <aether/types.h>
#include <kernel/log.h>
#include <kernel/spinlock.h>

#define RNG_TIMEOUT_NS UINT64_C(1000000)
#define VIRTIO_ACKNOWLEDGE 1U
#define VIRTIO_DRIVER 2U
#define VIRTIO_DRIVER_OK 4U
#define VIRTIO_FEATURES_OK 8U
#define VIRTIO_NEEDS_RESET 64U
#define VIRTIO_FAILED 128U

/* A single descriptor is sufficient for the bounded kernel-info request.
 * This page remains pinned even if a device stops completing requests. */
static struct {
    struct {
        uint64_t address;
        uint32_t length;
        uint16_t flags;
        uint16_t next;
    } descriptor;
    struct {
        uint16_t flags;
        volatile uint16_t index;
        uint16_t ring[1];
        uint16_t used_event;
    } available;
    struct {
        uint16_t flags;
        volatile uint16_t index;
        volatile uint32_t id;
        volatile uint32_t length;
        uint16_t available_event;
    } used;
    volatile uint8_t bytes[AETHER_INFO_RANDOM_MAX];
} queue __attribute__((aligned(PAGE_SIZE)));

_Static_assert(sizeof(queue) <= PAGE_SIZE, "entropy DMA fits a pinned page");
_Static_assert(offsetof(__typeof__(queue), used) % 4 == 0,
               "split used ring alignment");

static volatile uint32_t *mmio;
static struct spinlock lock;
static uint16_t completed;
static bool pending;
static bool failed;
static uint8_t entropy[AETHER_INFO_RANDOM_MAX];
static size_t filled;

static uint32_t read_register(unsigned int offset) {
    uint32_t value = mmio[offset / 4];
    arch_barrier();
    return value;
}

static void write_register(unsigned int offset, uint32_t value) {
    arch_barrier();
    mmio[offset / 4] = value;
    arch_barrier();
}

static void write_address(unsigned int offset, const void *address) {
    uint64_t physical = virt_to_phys(address);
    write_register(offset, (uint32_t)physical);
    write_register(offset + 4, (uint32_t)(physical >> 32));
}

bool riscv_random_init(uint64_t physical) {
    if (mmio != NULL)
        return false;

    mmio = phys_to_virt(physical);
    if (read_register(0) != UINT32_C(0x74726976) || read_register(4) != 2 ||
        read_register(8) != 4)
        goto unavailable;

    write_register(0x70, 0);
    uint64_t start = arch_time_ns();
    while (read_register(0x70) != 0) {
        if (arch_time_ns() - start >= RNG_TIMEOUT_NS)
            goto unavailable;
        arch_relax();
    }

    write_register(0x70, VIRTIO_ACKNOWLEDGE | VIRTIO_DRIVER);
    write_register(0x14, 1);
    if ((read_register(0x10) & 1) == 0)
        goto unavailable;

    /* Only VERSION_1 is negotiated: split rings, no event-index or IOMMU.
     * This backend has the same coherent QEMU virt restriction as device.c. */
    write_register(0x24, 0);
    write_register(0x20, 0);
    write_register(0x24, 1);
    write_register(0x20, 1);
    write_register(0x70,
                   VIRTIO_ACKNOWLEDGE | VIRTIO_DRIVER | VIRTIO_FEATURES_OK);
    if ((read_register(0x70) & VIRTIO_FEATURES_OK) == 0)
        goto unavailable;

    write_register(0x30, 0);
    if (read_register(0x44) != 0 || read_register(0x34) == 0)
        goto unavailable;

    memset(&queue, 0, sizeof(queue));
    queue.descriptor.address = virt_to_phys((const void *)queue.bytes);
    queue.descriptor.length = sizeof(queue.bytes);
    queue.descriptor.flags = 2; /* Device writes entropy into the buffer. */
    queue.available.flags = 1;  /* Poll; external IRQ support is independent. */
    write_register(0x38, 1);
    write_address(0x80, &queue.descriptor);
    write_address(0x90, &queue.available);
    write_address(0xa0, &queue.used);
    write_register(0x44, 1);
    write_register(0x70, VIRTIO_ACKNOWLEDGE | VIRTIO_DRIVER |
                             VIRTIO_FEATURES_OK | VIRTIO_DRIVER_OK);
    log_printf(LOG_INFO, "entropy: virtio-rng available");
    return true;

unavailable:
    failed = true;
    if (read_register(0) == UINT32_C(0x74726976) && read_register(4) == 2 &&
        read_register(8) == 4)
        write_register(0x70, read_register(0x70) | VIRTIO_FAILED);
    log_printf(LOG_WARN, "entropy: virtio-rng unavailable");
    return false;
}

static int refill(uint64_t start) {
    uint32_t status = read_register(0x70);
    if ((status & (VIRTIO_NEEDS_RESET | VIRTIO_FAILED)) != 0 ||
        (status & VIRTIO_DRIVER_OK) == 0)
        goto invalid;

    if (!pending) {
        queue.descriptor.length = (uint32_t)(sizeof(entropy) - filled);
        arch_barrier();
        queue.available.index = (uint16_t)(completed + 1U);
        arch_barrier();
        pending = true;
        write_register(0x50, 0);
    }

    while (queue.used.index == completed) {
        if (arch_time_ns() - start >= RNG_TIMEOUT_NS)
            return AETHER_BUSY;
        arch_relax();
    }

    arch_barrier();
    /* A timeout never reuses an in-flight descriptor. On the next call its
     * eventual completion is consumed, checked and only then recycled. */
    if (queue.used.index != (uint16_t)(completed + 1U) || queue.used.id != 0 ||
        queue.used.length == 0 || queue.used.length > queue.descriptor.length)
        goto invalid;

    completed = queue.used.index;
    size_t received = queue.used.length;
    for (size_t index = 0; index < received; ++index) {
        entropy[filled + index] = queue.bytes[index];
        queue.bytes[index] = 0;
    }
    filled += received;
    pending = false;

    uint32_t interrupt = read_register(0x60);
    if (interrupt != 0)
        write_register(0x64, interrupt);
    return AETHER_OK;

invalid:
    failed = true;
    write_register(0x70, status | VIRTIO_FAILED);
    volatile uint8_t *clear = entropy;
    for (size_t index = 0; index < sizeof(entropy); ++index)
        clear[index] = 0;
    filled = 0;
    return AETHER_FAULT;
}

int arch_random_read(void *buffer, size_t length) {
    if (mmio == NULL)
        return arch_timing_random_read(buffer, length);

    uint64_t flags = arch_irq_save();
    if (atomic_exchange_explicit(&lock.held, true, memory_order_acquire)) {
        arch_irq_restore(flags);
        return AETHER_BUSY;
    }

    int result = AETHER_OK;
    if (failed) {
        result = AETHER_NOT_SUPPORTED;
        goto out;
    }

    uint64_t start = arch_time_ns();
    uint8_t *bytes = buffer;
    while (length != 0) {
        size_t count = MIN(length, sizeof(entropy));
        while (filled < count) {
            result = refill(start);
            if (result != AETHER_OK)
                goto out;
        }

        memcpy(bytes, entropy, count);
        filled -= count;
        memmove(entropy, entropy + count, filled);
        volatile uint8_t *clear = entropy + filled;
        for (size_t index = 0; index < count; ++index)
            clear[index] = 0;
        bytes += count;
        length -= count;
    }

out:
    spin_unlock_irqrestore(&lock, flags);
    return result;
}
