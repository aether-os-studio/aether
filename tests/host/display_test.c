#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/gpu/display/main.c"

static unsigned int allocated, destroyed, handles;
static bool in_callback, blocked;
static display_complete completion;
static void *completion_argument;
static int submit_result = AETHER_OK;
void *ucalloc(size_t count, size_t size) {
    void *result = calloc(count, size);
    assert(result != NULL);
    ++allocated;
    return result;
}
void ufree(void *pointer) {
    if (pointer != NULL) {
        assert(allocated != 0);
        --allocated;
        free(pointer);
    }
}
static int create(void *state, uint32_t context, uint32_t resource,
                  const struct aether_display_resource *settings,
                  aether_handle_t memory, size_t size,
                  display_complete complete, void *argument) {
    (void)state;
    (void)context;
    (void)resource;
    (void)settings;
    assert(memory != 0 && size != 0 && completion == NULL);
    if (submit_result == AETHER_OK) {
        completion = complete;
        completion_argument = argument;
    }
    return submit_result;
}
static int destroy(void *state, uint32_t resource) {
    (void)state;
    assert(resource != 0 && !in_callback);
    ++destroyed;
    return AETHER_OK;
}
static unsigned int boot_changes;
static bool boot_enabled = true;
static int boot_access(void *state, bool enable) {
    (void)state;
    ++boot_changes;
    boot_enabled = enable;
    return AETHER_OK;
}
static const struct display_device_ops ops = {
    .create_3d = create, .destroy = destroy, .boot_access = boot_access};
int virtio_display_open(struct display_device *device,
                        aether_handle_t authority,
                        const struct aether_device_info *info) {
    (void)device;
    (void)authority;
    (void)info;
    abort();
}
int virtio_gpu_cdev_start(aether_handle_t bus, aether_handle_t endpoint,
                          uint32_t number) {
    (void)bus;
    (void)endpoint;
    (void)number;
    abort();
}
int aether_memory_same(aether_handle_t first, aether_handle_t second) {
    return first == second;
}
int64_t aether_clock(enum aether_clock clock) {
    (void)clock;
    return 1;
}
int aether_destroy_handle(aether_handle_t handle) {
    assert(!in_callback && handle != 0);
    ++handles;
    return AETHER_OK;
}
int aether_channel_send(aether_handle_t channel,
                        const struct aether_message *message) {
    (void)channel;
    (void)message;
    return blocked ? AETHER_BUSY : AETHER_CLOSED;
}
int aether_channel_status(aether_handle_t channel) {
    (void)channel;
    return AETHER_OK;
}
int64_t aether_memory_create(size_t size, uint32_t protections) {
    (void)size;
    (void)protections;
    abort();
}
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       uint64_t offset, uint64_t size, uint32_t protections) {
    (void)space;
    (void)memory;
    (void)offset;
    (void)size;
    (void)protections;
    abort();
}
int aether_unmap(aether_handle_t space, uint64_t address, uint64_t size) {
    (void)space;
    (void)address;
    (void)size;
    abort();
}
int aether_dma_info(aether_handle_t memory, struct aether_dma_info *info) {
    (void)memory;
    (void)info;
    abort();
}
int aether_dma_sync(aether_handle_t memory, size_t offset, size_t length,
                    uint32_t direction) {
    (void)memory;
    (void)offset;
    (void)length;
    (void)direction;
    abort();
}
int64_t aether_get_kernel_info(uint64_t selector, uint64_t offset, void *buffer,
                               size_t capacity) {
    (void)selector;
    (void)offset;
    (void)buffer;
    (void)capacity;
    abort();
}
int aether_log_print(enum aether_log_level level, const char *message,
                     size_t length) {
    (void)level;
    (void)message;
    (void)length;
    return AETHER_OK;
}
int aether_yield(void) { abort(); }
int64_t aether_queue_create(uint32_t capacity) {
    (void)capacity;
    abort();
}
int64_t aether_queue_map(aether_handle_t queue, aether_handle_t space,
                         uint64_t hint) {
    (void)queue;
    (void)space;
    (void)hint;
    abort();
}
int64_t aether_channel_create(aether_handle_t queue) {
    (void)queue;
    abort();
}
int aether_queue_receive(aether_handle_t queue,
                         const struct aether_queue_header *mapping,
                         struct aether_completion *item,
                         aether_handle_t *memory) {
    (void)queue;
    (void)mapping;
    (void)item;
    (void)memory;
    abort();
}
int aether_wait_queues(const struct aether_queue_wait *queues, size_t count,
                       uint64_t deadline) {
    (void)queues;
    (void)count;
    (void)deadline;
    abort();
}
int ambus_register(aether_handle_t bus, aether_handle_t endpoint,
                   const char *name, uint64_t cookie) {
    (void)bus;
    (void)endpoint;
    (void)name;
    (void)cookie;
    abort();
}
int ambus_decode(const struct aether_completion *item,
                 struct ambus_control *control) {
    (void)item;
    (void)control;
    abort();
}
int aether_display_decode(const struct aether_completion *item,
                          struct aether_display_control *control) {
    (void)item;
    (void)control;
    abort();
}
static struct buffer *new_buffer(struct connection *owner) {
    struct buffer *buffer = allocate_buffer();
    assert(buffer != NULL);
    buffer->resource = next_resource++;
    buffer->memory = 42;
    buffer->address = 4096;
    buffer->size = 4096;
    publish_buffer(buffer);
    assert(retain_buffer(owner, buffer) == AETHER_OK);
    return buffer;
}
static void finish(int result) {
    display_complete complete = completion;
    void *argument = completion_argument;
    assert(complete != NULL);
    completion = NULL;
    in_callback = true;
    complete(argument, result);
    in_callback = false;
}
static void reset(void) {
    collect_buffers();
    for (unsigned int index = 0; index < CONNECTION_LIMIT; ++index) {
        struct connection *connection = &display.connections[index];
        assert(connection->references == NULL);
        uhashmap_destroy(&connection->buffers);
    }
    uhashmap_destroy(&display.identifiers);
    uhashmap_destroy(&display.addresses);
    assert(display.buffers == NULL && allocated == 0);
    display = (struct display){.device = {.ops = &ops}};
}
static const struct aether_display_resource settings = {.width = 16,
                                                        .height = 16};
static void test_creation(int result) {
    struct connection *owner = &display.connections[0];
    struct connection *other = &display.connections[1];
    struct buffer *buffer = new_buffer(owner);
    uint32_t identifier = buffer->resource;
    assert(create_resource_3d(owner, buffer, 1, &settings) == AETHER_OK);
    assert(owner->stage == STAGE_RESOURCE && buffer->references == 2);
    assert(create_resource_3d(other, buffer, 1, &settings) == AETHER_BUSY);
    release_buffer(owner, owner->references);
    assert(buffer->references == 1 && retired_buffers == NULL);
    unsigned int old_destroyed = destroyed;
    finish(result);
    assert(owner->stage == STAGE_IDLE && owner->responding);
    assert(owner->last_status == result && retired_buffers == buffer);
    assert(find_buffer(identifier) == NULL && find_buffer_at(4096) == NULL);
    assert(destroyed == old_destroyed);
    reset();
    assert(destroyed == old_destroyed + (result == AETHER_OK ? 2 : 1));
}
static void test_import_failure(void) {
    struct connection *owner = &display.connections[0];
    struct connection *importer = &display.connections[1];
    struct buffer *buffer = new_buffer(owner);
    buffer->resource3d = next_resource++;
    assert(retain_buffer(importer, buffer) == AETHER_OK);
    importer->pending_buffer = buffer;
    importer->stage = STAGE_RESOURCE;
    release_buffer(owner, owner->references);
    in_callback = true;
    resource_imported(importer, AETHER_FAULT);
    in_callback = false;
    assert(importer->references == NULL && retired_buffers == buffer);
    assert(importer->last_status == AETHER_FAULT);
    reset();
}
static void test_backpressure(void) {
    struct connection *owner = &display.connections[0];
    owner->active = true;
    struct buffer *buffer = new_buffer(owner);
    assert(create_resource_3d(owner, buffer, 1, &settings) == AETHER_OK);
    finish(AETHER_OK);
    assert(create_resource_3d(owner, buffer, 1, &settings) == AETHER_INVALID);
    blocked = true;
    assert(!flush_response(owner) && owner->active &&
           owner->references != NULL);
    blocked = false;
    assert(!flush_response(owner) && !owner->active);
    reset();
}
static void test_resource_owner(void) {
    struct connection *owner = &display.connections[0];
    struct connection *other = &display.connections[1];
    struct buffer *buffer = new_buffer(owner);
    display.renderer.present = true;
    struct aether_display_resource request = settings;
    request.buffer = buffer->resource;
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation =
                                                 AETHER_DISPLAY_RESOURCE};
    memcpy(control.arguments, &request, sizeof(request));
    struct aether_message message = {.control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    serve(other, &message);
    assert(other->last_status == AETHER_NOT_FOUND && completion == NULL);
    assert(buffer->references == 1);
    owner->context = 1;
    serve(owner, &message);
    assert(owner->stage == STAGE_RESOURCE && completion != NULL);
    poll_connection(owner);
    assert(owner->stage == STAGE_RESOURCE);
    finish(AETHER_OK);
    owner->context = 0;
    release_buffer(owner, owner->references);
    reset();
}

static void test_cpu_buffers(void) {
    struct connection *owner = &display.connections[0];
    struct buffer *dma = new_buffer(owner);
    struct buffer *cpu[2];
    for (size_t index = 0; index < 2; ++index) {
        cpu[index] = allocate_buffer();
        assert(cpu[index] != NULL);
        cpu[index]->resource = next_resource++;
        cpu[index]->memory = 42;
        publish_buffer(cpu[index]);
        assert(retain_buffer(owner, cpu[index]) == AETHER_OK);
    }
    assert(display.identifiers.count == 3 && display.addresses.count == 1);
    assert(find_buffer_at(0) == NULL && find_buffer_at(4096) == dma);
    for (size_t index = 0; index < 2; ++index) {
        uint32_t identifier = cpu[index]->resource;
        struct buffer_reference *reference =
            uhashmap_get(&owner->buffers, identifier);
        release_buffer(owner, reference);
        collect_buffers();
        assert(find_buffer(identifier) == NULL);
        assert(find_buffer_at(4096) == dma && display.addresses.count == 1);
    }
    release_buffer(owner, owner->references);
    reset();
}

static void test_boot_access(void) {
    struct connection *first = &display.connections[0];
    struct connection *second = &display.connections[1];
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation =
                                                 AETHER_DISPLAY_BOOT_ACCESS};
    struct aether_message message = {.control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    serve(first, &message);
    assert(first->last_status == AETHER_NOT_SUPPORTED && boot_changes == 0);
    display.device.info.boot_framebuffer = true;
    first->master = true;
    serve(first, &message);
    assert(first->last_status == AETHER_NOT_SUPPORTED && boot_changes == 0);
    first->master = false;
    serve(first, &message);
    assert(first->last_status == AETHER_OK && !boot_enabled &&
           boot_changes == 1);
    serve(first, &message);
    serve(second, &message);
    assert(display.boot_holds == 2 && boot_changes == 1);
    close_connection(first);
    assert(display.boot_holds == 1 && !boot_enabled);
    close_connection(second);
    assert(display.boot_holds == 0 && boot_enabled && boot_changes == 2);
    control.arguments[0] = 2;
    memcpy(message.control, &control, sizeof(control));
    serve(first, &message);
    assert(first->last_status == AETHER_INVALID && boot_changes == 2);
    assert(set_boot_access(first, false) == AETHER_OK);
    assert(set_boot_access(first, true) == AETHER_OK);
    assert(display.boot_holds == 0 && boot_enabled && boot_changes == 4);
    assert(set_boot_access(first, false) == AETHER_OK);
    display.retiring = true;
    assert(set_boot_access(first, true) == AETHER_CLOSED);
    close_connection(first);
    assert(display.boot_holds == 0 && !boot_enabled && boot_changes == 5);
    reset();
}

int main(void) {
    display.device.ops = &ops;
    test_creation(AETHER_OK);
    test_creation(AETHER_FAULT);
    test_import_failure();
    test_backpressure();
    test_resource_owner();
    struct connection *owner = &display.connections[0];
    struct buffer *buffer = new_buffer(owner);
    submit_result = AETHER_BUSY;
    assert(create_resource_3d(owner, buffer, 1, &settings) == AETHER_BUSY);
    assert(!buffer->creating && buffer->references == 1);
    assert(owner->stage == STAGE_IDLE && owner->pending_buffer == NULL);
    release_buffer(owner, owner->references);
    reset();
    assert(handles == 6);
    test_cpu_buffers();
    test_boot_access();
    puts("Display asynchronous lifetime PASS");
    return 0;
}
