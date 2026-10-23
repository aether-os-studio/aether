#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/gpu/virtio-gpu/device.c"

struct pending {
    bool active;
    void (*complete)(void *, int, const void *, uint32_t);
    void *argument;
    uint32_t length;
    uint8_t command[8192];
};
static struct pending commands[VIRTIO_GPU_SLOTS];
static unsigned int allocations, submissions, fail_submission;
static bool fail_allocation, fail_backing;

void *ucalloc(size_t count, size_t size) {
    if (fail_allocation)
        return NULL;
    void *result = calloc(count, size);
    assert(result != NULL);
    ++allocations;
    return result;
}
void ufree(void *pointer) {
    if (pointer != NULL) {
        assert(allocations != 0);
        --allocations;
        free(pointer);
    }
}
int virtio_gpu_submit(struct virtio_gpu *gpu,
                      void (*complete)(void *, int, const void *, uint32_t),
                      void *context, const void *command, uint32_t length,
                      uint32_t type) {
    (void)gpu;
    assert(type == VIRTIO_GPU_RESP_OK_NODATA);
    ++submissions;
    if (submissions == fail_submission)
        return AETHER_FAULT;
    for (unsigned int index = 0; index < VIRTIO_GPU_SLOTS; ++index) {
        if (commands[index].active)
            continue;
        struct pending *request = &commands[index];
        assert(length <= sizeof(request->command));
        *request = (struct pending){.active = true,
                                    .complete = complete,
                                    .argument = context,
                                    .length = length};
        memcpy(request->command, command, length);
        return AETHER_OK;
    }
    return AETHER_BUSY;
}
int virtio_gpu_submit_memory(struct virtio_gpu *gpu,
                             void (*complete)(void *, int, const void *,
                                              uint32_t),
                             void *context, const void *command,
                             uint32_t length, aether_handle_t memory,
                             uint64_t offset, uint32_t payload, uint32_t type) {
    (void)memory;
    (void)offset;
    (void)payload;
    return virtio_gpu_submit(gpu, complete, context, command, length, type);
}
int aether_dma_run(aether_handle_t memory, uint32_t index,
                   struct aether_dma_run *run) {
    assert(memory != 0);
    if (fail_backing || index != 0)
        return AETHER_NOT_FOUND;
    *run = (struct aether_dma_run){.address = memory * 4096, .length = 4096};
    return AETHER_OK;
}
int64_t aether_dma_create(aether_handle_t device, size_t size) {
    (void)device;
    (void)size;
    return AETHER_NOT_SUPPORTED;
}
int64_t aether_dma_create_runs(aether_handle_t device, size_t size) {
    return aether_dma_create(device, size);
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, uint64_t size, uint32_t protection) {
    (void)space;
    (void)memory;
    (void)offset;
    (void)size;
    (void)protection;
    return AETHER_NOT_SUPPORTED;
}
int aether_unmap(aether_handle_t space, uint64_t address, uint64_t size) {
    (void)space;
    (void)address;
    (void)size;
    return AETHER_OK;
}
int aether_destroy_handle(aether_handle_t handle) {
    (void)handle;
    return AETHER_OK;
}
int aether_log_print(enum aether_log_level level, const char *message,
                     size_t length) {
    (void)level;
    (void)message;
    (void)length;
    return AETHER_OK;
}
int aether_yield(void) { abort(); }
int virtio_gpu_start(struct virtio_gpu *gpu) {
    (void)gpu;
    abort();
}
int virtio_gpu_poll(struct virtio_gpu *gpu) {
    (void)gpu;
    abort();
}
void virtio_gpu_stop(struct virtio_gpu *gpu) { (void)gpu; }
int virtio_mmio_open(struct virtio_transport *transport,
                     aether_handle_t authority,
                     const struct aether_device_info *info) {
    (void)transport;
    (void)authority;
    (void)info;
    return AETHER_NOT_SUPPORTED;
}
int virtio_pci_open(struct virtio_transport *transport,
                    aether_handle_t authority,
                    const struct aether_device_info *info) {
    return virtio_mmio_open(transport, authority, info);
}
void virtio_transport_release(struct virtio_transport *transport) {
    (void)transport;
}

struct outcome {
    unsigned int count;
    int result;
};
static void finished(void *argument, int result) {
    struct outcome *outcome = argument;
    assert(outcome->count++ == 0);
    outcome->result = result;
}
static void complete_command(uint32_t type, uint32_t context, int result) {
    for (unsigned int index = 0; index < VIRTIO_GPU_SLOTS; ++index) {
        struct pending *request = &commands[index];
        if (!request->active)
            continue;
        struct virtio_gpu_ctrl_hdr header;
        memcpy(&header, request->command, sizeof(header));
        if (header.type != type || header.context != context)
            continue;
        void (*complete)(void *, int, const void *, uint32_t) =
            request->complete;
        void *argument = request->argument;
        request->active = false;
        struct virtio_gpu_ctrl_hdr response = {
            .type = result == AETHER_OK ? VIRTIO_GPU_RESP_OK_NODATA
                                        : VIRTIO_GPU_RESP_ERR_UNSPEC};
        complete(argument, result, &response, sizeof(response));
        return;
    }
    assert(!"missing command");
}
static void check_idle(struct virtio_display *state) {
    assert(allocations == 0);
    for (unsigned int index = 0; index < VIRTIO_GPU_SLOTS; ++index) {
        assert(!commands[index].active);
        assert(!state->callbacks[index].active);
    }
}
static const struct aether_display_resource settings = {
    .width = 16, .height = 16, .depth = 1, .array_size = 1};
static int create(struct virtio_display *state, uint32_t context,
                  struct outcome *outcome) {
    return device_create_3d(state, context, context + 10, &settings, context,
                            1024, finished, outcome);
}
static void test_interleaved(void) {
    struct virtio_display state = {0};
    struct outcome first = {0}, second = {0}, flush = {0};
    assert(create(&state, 1, &first) == AETHER_OK);
    assert(create(&state, 2, &second) == AETHER_OK);
    struct display_rect rect = {.width = 16, .height = 16};
    assert(device_flush(&state, 10, &rect, finished, &flush) == AETHER_OK);
    complete_command(VIRTIO_GPU_CMD_RESOURCE_FLUSH, 0, AETHER_OK);
    assert(flush.count == 1 && first.count == 0 && second.count == 0);
    complete_command(VIRTIO_GPU_CMD_RESOURCE_CREATE_3D, 2, AETHER_OK);
    complete_command(VIRTIO_GPU_CMD_RESOURCE_CREATE_3D, 1, AETHER_OK);
    for (unsigned int index = 0; index < VIRTIO_GPU_SLOTS; ++index) {
        if (!commands[index].active)
            continue;
        struct virtio_gpu_resource_attach_backing command;
        memcpy(&command, commands[index].command, sizeof(command));
        struct virtio_gpu_memory_entry entry;
        memcpy(&entry, commands[index].command + sizeof(command),
               sizeof(entry));
        assert(command.resource == command.header.context + 10);
        assert(command.entries == 1 && entry.length == 1024);
        assert(entry.address == command.header.context * 4096);
    }
    complete_command(VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, 1, AETHER_OK);
    complete_command(VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, 2, AETHER_OK);
    complete_command(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, 2, AETHER_OK);
    assert(second.count == 1 && first.count == 0);
    complete_command(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, 1, AETHER_OK);
    assert(first.count == 1 && first.result == AETHER_OK);
    assert(second.result == AETHER_OK);
    check_idle(&state);
}
static void test_saturated(void) {
    struct virtio_display state = {0};
    struct outcome outcomes[VIRTIO_GPU_SLOTS + 1] = {0};
    for (uint32_t context = 1; context <= VIRTIO_GPU_SLOTS; ++context)
        assert(create(&state, context, &outcomes[context - 1]) == AETHER_OK);
    assert(create(&state, 20, &outcomes[VIRTIO_GPU_SLOTS]) == AETHER_BUSY);
    assert(outcomes[VIRTIO_GPU_SLOTS].count == 0);
    for (uint32_t context = 1; context <= VIRTIO_GPU_SLOTS; ++context) {
        complete_command(VIRTIO_GPU_CMD_RESOURCE_CREATE_3D, context, AETHER_OK);
        complete_command(VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, context,
                         AETHER_OK);
        complete_command(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, context,
                         AETHER_OK);
        assert(outcomes[context - 1].count == 1);
        assert(outcomes[context - 1].result == AETHER_OK);
    }
    check_idle(&state);
}

static void test_failure(unsigned int stage, bool cleanup_failure) {
    struct virtio_display state = {0};
    struct outcome outcome = {0};
    assert(create(&state, 1, &outcome) == AETHER_OK);
    complete_command(VIRTIO_GPU_CMD_RESOURCE_CREATE_3D, 1,
                     stage == 0 ? AETHER_FAULT : AETHER_OK);
    if (stage > 0)
        complete_command(VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, 1,
                         stage == 1 ? AETHER_FAULT : AETHER_OK);
    if (stage > 1)
        complete_command(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, 1, AETHER_FAULT);
    if (stage > 0) {
        assert(outcome.count == 0);
        complete_command(VIRTIO_GPU_CMD_RESOURCE_UNREF, 0,
                         cleanup_failure ? AETHER_CLOSED : AETHER_OK);
    }
    assert(outcome.count == 1 && outcome.result == AETHER_FAULT);
    check_idle(&state);
}
static void test_submission_failure(unsigned int stage) {
    struct virtio_display state = {0};
    struct outcome outcome = {0};
    fail_submission = submissions + (stage == 3 ? 3 : stage + 1);
    int result = create(&state, 1, &outcome);
    if (stage == 0) {
        assert(result == AETHER_FAULT && outcome.count == 0);
    } else {
        assert(result == AETHER_OK);
        complete_command(VIRTIO_GPU_CMD_RESOURCE_CREATE_3D, 1, AETHER_OK);
        if (stage > 1)
            complete_command(VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING, 1,
                             stage == 3 ? AETHER_FAULT : AETHER_OK);
        if (stage < 3)
            complete_command(VIRTIO_GPU_CMD_RESOURCE_UNREF, 0, AETHER_OK);
        assert(outcome.count == 1 && outcome.result == AETHER_FAULT);
    }
    fail_submission = 0;
    check_idle(&state);
}
int main(void) {
    test_interleaved();
    test_saturated();
    for (unsigned int stage = 0; stage < 3; ++stage) {
        test_failure(stage, false);
        test_failure(stage, true);
    }
    for (unsigned int stage = 0; stage < 4; ++stage)
        test_submission_failure(stage);
    struct virtio_display state = {0};
    struct outcome outcome = {0};
    fail_allocation = true;
    assert(create(&state, 1, &outcome) == AETHER_NO_MEMORY);
    fail_allocation = false;
    assert(outcome.count == 0);
    fail_backing = true;
    assert(create(&state, 1, &outcome) == AETHER_OK);
    complete_command(VIRTIO_GPU_CMD_RESOURCE_CREATE_3D, 1, AETHER_OK);
    complete_command(VIRTIO_GPU_CMD_RESOURCE_UNREF, 0, AETHER_OK);
    assert(outcome.count == 1 && outcome.result == AETHER_LIMIT);
    fail_backing = false;
    check_idle(&state);
    puts("GPU asynchronous resource lifecycle PASS");
    return 0;
}
