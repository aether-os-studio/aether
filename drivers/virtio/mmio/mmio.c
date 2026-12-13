#include "../transport.h"
#include <aether/info.h>
#include <aether/io.h>
#include <aether/syscall.h>

static uint32_t read_register(struct virtio_transport *transport,
                              size_t offset) {
    uint32_t value = *(volatile uint32_t *)(transport->registers + offset);
    aether_io_barrier();
    return value;
}

static void write_register(struct virtio_transport *transport, size_t offset,
                           uint32_t value) {
    aether_io_barrier();
    *(volatile uint32_t *)(transport->registers + offset) = value;
    aether_io_barrier();
}

static uint64_t features(struct virtio_transport *transport) {
    write_register(transport, 0x14, 1);
    uint64_t value = (uint64_t)read_register(transport, 0x10) << 32;
    write_register(transport, 0x14, 0);
    return value | read_register(transport, 0x10);
}

static void set_features(struct virtio_transport *transport, uint64_t value) {
    write_register(transport, 0x24, 1);
    write_register(transport, 0x20, (uint32_t)(value >> 32));
    write_register(transport, 0x24, 0);
    write_register(transport, 0x20, (uint32_t)value);
}

static uint32_t get_status(struct virtio_transport *transport) {
    return read_register(transport, 0x70);
}

static void set_status(struct virtio_transport *transport, uint32_t value) {
    write_register(transport, 0x70, value);
}

static void write_address(struct virtio_transport *transport, size_t offset,
                          uint64_t address) {
    write_register(transport, offset, (uint32_t)address);
    write_register(transport, offset + 4, (uint32_t)(address >> 32));
}

static uint16_t queue_size(struct virtio_transport *transport, uint16_t index) {
    write_register(transport, 0x30, index);
    uint32_t size = read_register(transport, 0x34);
    return size <= UINT16_MAX ? (uint16_t)size : 0;
}

static int setup_queue(struct virtio_transport *transport, uint16_t index,
                       uint16_t size, uint64_t descriptors, uint64_t available,
                       uint64_t used) {
    write_register(transport, 0x30, index);
    if (read_register(transport, 0x44) != 0 ||
        read_register(transport, 0x34) < size)
        return AETHER_NOT_SUPPORTED;
    write_register(transport, 0x38, size);
    write_address(transport, 0x80, descriptors);
    write_address(transport, 0x90, available);
    write_address(transport, 0xa0, used);
    write_register(transport, 0x44, 1);
    return AETHER_OK;
}

static void notify(struct virtio_transport *transport, uint16_t index) {
    write_register(transport, 0x50, index);
}

static void set_config(struct virtio_transport *transport, uint32_t offset,
                       uint32_t value) {
    write_register(transport, 0x100 + offset, value);
}

static uint32_t config(struct virtio_transport *transport, uint32_t offset) {
    return read_register(transport, 0x100 + offset);
}

static uint32_t generation(struct virtio_transport *transport) {
    return read_register(transport, 0xfc);
}

static uint32_t acknowledge(struct virtio_transport *transport) {
    uint32_t pending = read_register(transport, 0x60);
    if (pending != 0)
        write_register(transport, 0x64, pending);
    return pending;
}

static const struct virtio_transport_ops mmio_ops = {
    .features = features,
    .set_features = set_features,
    .status = get_status,
    .set_status = set_status,
    .queue_size = queue_size,
    .queue = setup_queue,
    .notify = notify,
    .config = config,
    .set_config = set_config,
    .generation = generation,
    .acknowledge = acknowledge,
};

int virtio_mmio_open(struct virtio_transport *transport,
                     aether_handle_t authority,
                     const struct aether_device_info *info) {
    if (info->kind != AETHER_DEVICE_VIRTIO_MMIO || info->size < 0x200)
        return AETHER_NOT_SUPPORTED;
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
        sizeof(kernel))
        return AETHER_INVALID;
    size_t offset = info->address & (kernel.page_size - 1U);
    if (info->size > SIZE_MAX - offset - kernel.page_size)
        return AETHER_INVALID;
    size_t size = (offset + info->size + kernel.page_size - 1U) &
                  ~((size_t)kernel.page_size - 1U);
    /* Releasing a probe can briefly reset the shared DMA domain while other
     * drivers enumerate it. That is a transient busy result, not no device. */
    int64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + INT64_C(1000000000);
    int64_t device;
    do {
        device = aether_device_open(authority, info->index);
        if (device == AETHER_BUSY)
            (void)aether_yield();
    } while (device == AETHER_BUSY &&
             aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    if (device < 0)
        return (int)device;
    int64_t address = aether_map_any(0, (uint64_t)device, 0, size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        (void)aether_destroy_handle((uint64_t)device);
        return (int)address;
    }
    *transport = (struct virtio_transport){
        .ops = &mmio_ops,
        .device = (uint64_t)device,
        .dma_coherent = (info->flags & AETHER_DEVICE_DMA_COHERENT) != 0,
        .window_count = 1,
        .windows = {{.device = (uint64_t)device,
                     .address = (uintptr_t)address,
                     .size = size}},
        .registers = (void *)((uintptr_t)address + offset)};
    if (read_register(transport, 0) != UINT32_C(0x74726976) ||
        read_register(transport, 4) != 2) {
        virtio_transport_close(transport);
        return AETHER_NOT_SUPPORTED;
    }
    transport->device_id = read_register(transport, 8);
    return AETHER_OK;
}
