#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/gpu/virtio-gpu/gpu.c"

static uint8_t pixels[3][4096];
static unsigned int pins, completed, notifications;
static int expected = AETHER_OK;
static bool sync_failure;
static unsigned int sync_calls, fail_sync;
static size_t requested_pool;
static uint64_t device_features = VIRTIO_F_VERSION_1;
static uint32_t device_status =
    VIRTIO_STATUS_DRIVER_OK | VIRTIO_STATUS_FEATURES_OK;
static uint32_t interrupt_status;
static unsigned int status_reads, acknowledgements;

int64_t ddi_dma_create(aether_handle_t device, size_t size) {
    (void)device;
    requested_pool = size;
    return AETHER_NOT_SUPPORTED;
}
int aether_dma_info(aether_handle_t memory, struct aether_dma_info *info) {
    assert(memory == 1);
    *info = (struct aether_dma_info){(uintptr_t)pixels[0], sizeof(pixels)};
    return AETHER_OK;
}
int aether_dma_run(aether_handle_t memory, uint32_t index,
                   struct aether_dma_run *run) {
    assert(memory == 1);
    if (index >= 3)
        return AETHER_NOT_FOUND;
    *run = (struct aether_dma_run){(uintptr_t)pixels[index], 4096};
    return AETHER_OK;
}
int aether_dma_sync(aether_handle_t memory, size_t offset, size_t length,
                    uint32_t direction) {
    (void)memory;
    (void)offset;
    (void)length;
    (void)direction;
    ++sync_calls;
    return sync_failure || (fail_sync != 0 && sync_calls == fail_sync)
               ? AETHER_FAULT
               : AETHER_OK;
}
int64_t aether_duplicate_handle(aether_handle_t handle,
                                aether_handle_t destination, uint32_t rights) {
    assert(handle == 1 && destination == 0 && rights == AETHER_RIGHT_READ);
    ++pins;
    return 2;
}
int aether_destroy_handle(aether_handle_t handle) {
    assert(handle == 2 && pins != 0);
    --pins;
    return AETHER_OK;
}
static int64_t now = 1;
int64_t aether_clock(enum aether_clock clock) {
    (void)clock;
    return now;
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, uint64_t size, uint32_t protection) {
    (void)space;
    (void)memory;
    (void)offset;
    (void)size;
    (void)protection;
    return (int64_t)(uintptr_t)pixels;
}
int aether_unmap(aether_handle_t space, uint64_t address, uint64_t size) {
    (void)space;
    (void)address;
    (void)size;
    return AETHER_OK;
}
int virtio_reset(struct virtio_transport *transport) {
    (void)transport;
    return AETHER_OK;
}
void virtio_transport_close(struct virtio_transport *transport) {
    (void)transport;
}
static uint32_t status(struct virtio_transport *transport) {
    (void)transport;
    ++status_reads;
    return device_status;
}
static uint32_t acknowledge(struct virtio_transport *transport) {
    (void)transport;
    ++acknowledgements;
    uint32_t pending = interrupt_status;
    interrupt_status = 0;
    return pending;
}
static void notify(struct virtio_transport *transport, uint16_t queue) {
    (void)transport;
    assert(queue == 0);
    ++notifications;
}
static uint64_t features(struct virtio_transport *transport) {
    (void)transport;
    return device_features;
}
static void set_features(struct virtio_transport *transport, uint64_t value) {
    (void)transport;
    (void)value;
}
static void set_status(struct virtio_transport *transport, uint32_t value) {
    (void)transport;
    (void)value;
}
static uint32_t config(struct virtio_transport *transport, uint32_t offset) {
    (void)transport;
    (void)offset;
    return 1;
}
static const struct virtio_transport_ops transport_ops = {
    .status = status,
    .acknowledge = acknowledge,
    .notify = notify,
    .features = features,
    .set_features = set_features,
    .set_status = set_status,
    .config = config};
static void complete(void *context, int result, const void *response,
                     uint32_t length) {
    (void)context;
    (void)response;
    (void)length;
    assert(result == expected);
    ++completed;
}
static void finish(struct virtio_gpu *gpu, unsigned int slot) {
    struct virtio_gpu_ctrl_hdr *response =
        (void *)(gpu->mapping + slot_offset(gpu, slot) + gpu->command_capacity);
    *response = (struct virtio_gpu_ctrl_hdr){.type = VIRTIO_GPU_RESP_OK_NODATA};
    struct used_ring *used = (void *)(gpu->mapping + USED_OFFSET);
    used->entries[used->index % VIRTIO_GPU_QUEUE_SIZE] =
        (struct used_element){slot * 2U, sizeof(*response)};
    ++used->index;
}
int main(void) {
    struct virtio_gpu startup = {
        .transport = {.ops = &transport_ops,
                      .device_id = VIRTIO_GPU_DEVICE_ID}};
    assert(virtio_gpu_start(&startup) == AETHER_NOT_SUPPORTED);
    assert(!startup.virgl &&
           startup.command_capacity == VIRTIO_GPU_2D_COMMAND_CAPACITY);
    assert(requested_pool < 128 * 1024);
    size_t compact = requested_pool;
    device_features |= UINT64_C(1) << VIRTIO_GPU_F_VIRGL;
    assert(virtio_gpu_start(&startup) == AETHER_NOT_SUPPORTED);
    assert(startup.virgl &&
           startup.command_capacity == VIRTIO_GPU_COMMAND_CAPACITY);
    assert(requested_pool - compact > 2 * 1024 * 1024);

    struct virtio_gpu gpu = {.indirect = true,
                             .command_capacity = VIRTIO_GPU_COMMAND_CAPACITY};
    gpu.mapping = (uintptr_t)calloc(1, pool_size(&gpu));
    assert(gpu.mapping != 0);
    gpu.physical = gpu.mapping;
    gpu.transport.ops = &transport_ops;
    struct virtio_gpu_cmd_submit command = {
        .header = {.type = VIRTIO_GPU_CMD_SUBMIT_3D}, .size = 5000};
    gpu.available = gpu.used = UINT16_MAX - 1U;
    struct used_ring *used = (void *)(gpu.mapping + USED_OFFSET);
    used->index = gpu.used;
    unsigned int previous_status = status_reads;
    for (unsigned int pass = 0; pass < 3; ++pass) {
        for (unsigned int slot = 0; slot < VIRTIO_GPU_SLOTS; ++slot) {
            assert(virtio_gpu_submit_memory(
                       &gpu, complete, NULL, &command, sizeof(command), 1, 4000,
                       5000, VIRTIO_GPU_RESP_OK_NODATA) == AETHER_OK);
            const struct descriptor *descriptors = (void *)gpu.mapping;
            const struct descriptor *chain =
                (void *)(uintptr_t)descriptors[slot * 2U].address;
            assert(descriptors[slot * 2U].flags == DESCRIPTOR_INDIRECT);
            assert(descriptors[slot * 2U].length == 5U * sizeof(*chain));
            assert(chain[1].address == (uintptr_t)pixels[0] + 4000 &&
                   chain[1].length == 96);
            assert(chain[2].address == (uintptr_t)pixels[1] &&
                   chain[2].length == 4096);
            assert(chain[3].address == (uintptr_t)pixels[2] &&
                   chain[3].length == 808);
            assert(chain[4].flags == DESCRIPTOR_WRITE);
            assert(chain[0].length == sizeof(command));
            assert(pins == slot + 1U);
        }
        assert(virtio_gpu_submit_memory(
                   &gpu, complete, NULL, &command, sizeof(command), 1, 0, 5000,
                   VIRTIO_GPU_RESP_OK_NODATA) == AETHER_BUSY);
        /* Return slots out of order, including across the 16-bit ring wrap. */
        for (unsigned int slot = VIRTIO_GPU_SLOTS; slot != 0; --slot)
            finish(&gpu, slot - 1U);
        assert(virtio_gpu_poll(&gpu) == AETHER_OK);
        assert(status_reads == previous_status);
        assert(pins == 0 && completed == (pass + 1U) * VIRTIO_GPU_SLOTS);
    }
    assert(virtio_gpu_submit_memory(&gpu, complete, NULL, &command,
                                    sizeof(command), 1, sizeof(pixels) - 1,
                                    5000, VIRTIO_GPU_RESP_OK_NODATA) ==
           AETHER_INVALID);
    sync_failure = true;
    assert(virtio_gpu_submit_memory(&gpu, complete, NULL, &command,
                                    sizeof(command), 1, 0, 5000,
                                    VIRTIO_GPU_RESP_OK_NODATA) == AETHER_FAULT);
    assert(pins == 0);
    sync_failure = false;
    sync_calls = 0;
    fail_sync = 3;
    assert(virtio_gpu_submit_memory(&gpu, complete, NULL, &command,
                                    sizeof(command), 1, 0, 5000,
                                    VIRTIO_GPU_RESP_OK_NODATA) == AETHER_FAULT);
    assert(pins == 0 && !gpu.failed);
    fail_sync = 0;
    gpu.indirect = false;
    memset(pixels, 0x5a, sizeof(pixels));
    assert(virtio_gpu_submit_memory(&gpu, complete, NULL, &command,
                                    sizeof(command), 1, 4000, 5000,
                                    VIRTIO_GPU_RESP_OK_NODATA) == AETHER_OK);
    assert(memcmp((void *)(gpu.mapping + SLOT_OFFSET + sizeof(command)),
                  (uint8_t *)pixels + 4000, 5000) == 0);
    finish(&gpu, 0);
    assert(virtio_gpu_poll(&gpu) == AETHER_OK && pins == 0);
    gpu.indirect = true;
    assert(virtio_gpu_submit_memory(&gpu, complete, NULL, &command,
                                    sizeof(command), 1, 0, 5000,
                                    VIRTIO_GPU_RESP_OK_NODATA) == AETHER_OK);
    expected = AETHER_FAULT;
    used->entries[used->index % VIRTIO_GPU_QUEUE_SIZE] =
        (struct used_element){1, 24};
    ++used->index;
    assert(virtio_gpu_poll(&gpu) == AETHER_FAULT && pins == 0);
    assert(virtio_gpu_submit_memory(
               &gpu, complete, NULL, &command, sizeof(command), 1, 0, 5000,
               VIRTIO_GPU_RESP_OK_NODATA) == AETHER_CLOSED);
    gpu.failed = false;
    gpu.available = gpu.used;
    used->index = gpu.used;
    unsigned int before = completed;
    sync_calls = 0;
    fail_sync = 6;
    assert(virtio_gpu_submit_memory(&gpu, complete, NULL, &command,
                                    sizeof(command), 1, 0, 5000,
                                    VIRTIO_GPU_RESP_OK_NODATA) == AETHER_FAULT);
    assert(gpu.failed && pins == 0 && completed == before + 1U);
    assert(notifications == 3U * VIRTIO_GPU_SLOTS + 2U);
    free((void *)gpu.mapping);
    gpu =
        (struct virtio_gpu){.command_capacity = VIRTIO_GPU_2D_COMMAND_CAPACITY};
    gpu.mapping = (uintptr_t)calloc(1, pool_size(&gpu));
    assert(gpu.mapping != 0);
    gpu.physical = gpu.mapping;
    gpu.transport.ops = &transport_ops;
    uint8_t backing[sizeof(struct virtio_gpu_resource_attach_backing) +
                    VIRTIO_GPU_BACKING_ENTRIES *
                        sizeof(struct virtio_gpu_memory_entry)] = {0};
    expected = AETHER_OK;
    for (unsigned int slot = 0; slot < VIRTIO_GPU_SLOTS; ++slot)
        assert(virtio_gpu_submit(&gpu, complete, NULL, backing, sizeof(backing),
                                 VIRTIO_GPU_RESP_OK_NODATA) == AETHER_OK);
    assert(virtio_gpu_submit(&gpu, complete, NULL, backing, sizeof(backing),
                             VIRTIO_GPU_RESP_OK_NODATA) == AETHER_BUSY);
    for (unsigned int slot = 0; slot < VIRTIO_GPU_SLOTS; ++slot)
        finish(&gpu, slot);
    assert(virtio_gpu_poll(&gpu) == AETHER_OK);
    previous_status = status_reads;
    unsigned int previous_acknowledgements = acknowledgements;
    interrupt_status = VIRTIO_INTERRUPT_CONFIG;
    assert(virtio_gpu_poll(&gpu) == AETHER_OK);
    assert(status_reads == previous_status + 1 && interrupt_status == 0);
    assert(acknowledgements == previous_acknowledgements + 1);
    assert(virtio_gpu_submit(&gpu, complete, NULL, backing, sizeof(backing),
                             VIRTIO_GPU_RESP_OK_NODATA) == AETHER_OK);
    device_status |= VIRTIO_STATUS_NEEDS_RESET;
    interrupt_status = VIRTIO_INTERRUPT_CONFIG;
    expected = AETHER_FAULT;
    before = completed;
    assert(virtio_gpu_poll(&gpu) == AETHER_OK);
    assert(acknowledgements == previous_acknowledgements + 1 &&
           completed == before);
    now += CONFIG_CHECK_NS;
    assert(virtio_gpu_poll(&gpu) == AETHER_FAULT);
    assert(gpu.failed && completed == before + 1 &&
           status_reads == previous_status + 2 && interrupt_status == 0);
    free((void *)gpu.mapping);
    puts("gpu queue: fragmented DMA, backpressure, wrap, fallback and reset "
         "passed");
}
