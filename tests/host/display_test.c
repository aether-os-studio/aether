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
void *umalloc(size_t size) { return ucalloc(1, size); }
void aether_cpu_relax(void) { abort(); }
uint32_t aether_online_cpus(void) { return 1; }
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
static unsigned int contexts;
static struct aether_display_submit submitted;
static int submit(void *state, uint32_t context, aether_handle_t memory,
                  const struct aether_display_submit *request,
                  display_complete complete, void *argument) {
    submitted = *request;
    return create(state, context, 0, NULL, memory, request->length, complete,
                  argument);
}
static struct display_renderer renderers[] = {{.id = 1}, {.id = 4}};
static int context_create(void *state, uint32_t context, uint32_t id) {
    assert(renderer(id) && renderer(id)->id == id);
    (void)state;
    assert(context != 0);
    ++contexts;
    return AETHER_OK;
}
static int context_destroy(void *state, uint32_t context) {
    (void)state;
    assert(context != 0 && contexts != 0);
    --contexts;
    return AETHER_OK;
}
static const struct display_device_ops ops = {.create_3d = create,
                                              .submit = submit,
                                              .destroy = destroy,
                                              .boot_access = boot_access,
                                              .context_create = context_create,
                                              .context_destroy =
                                                  context_destroy};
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
static aether_handle_t mapped;
int aether_memory_busy(aether_handle_t memory) { return memory == mapped; }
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
static struct {
    struct aether_queue_header header;
    struct aether_queue_consumer consumer;
    struct aether_queue_control control;
    struct aether_display_submit request;
} ring;

int device_port_open(struct device_port *port) {
    memset(&ring, 0, sizeof(ring));
    ring.header.consumer_offset =
        (uintptr_t)&ring.consumer - (uintptr_t)&ring.header;
    ring.header.control_offset =
        (uintptr_t)&ring.control - (uintptr_t)&ring.header;
    ring.header.fast_capacity = AETHER_QUEUE_FAST_CAPACITY;
    *port =
        (struct device_port){.queue = 1, .channel = 2, .mapping = &ring.header};
    return AETHER_OK;
}
void device_port_close(struct device_port *port) {
    *port = (struct device_port){0};
}
int aether_queue_receive_ordered(aether_handle_t queue,
                                 const struct aether_queue_header *mapping,
                                 uint64_t cookie, uint64_t mask,
                                 struct aether_completion *item,
                                 aether_handle_t *memory) {
    assert(queue == 1 && mapping == &ring.header && mask == UINT64_MAX);
    assert(cookie == ring.consumer.fast_head + 1 &&
           cookie <= ring.control.fast_tail);
    *memory = 0;
    *item = (struct aether_completion){.cookie = cookie,
                                       .control_length = sizeof(ring.request)};
    memcpy(item->control, &ring.request, sizeof(ring.request));
    ring.consumer.fast_head++;
    ring.request.offset += ring.request.length;
    return AETHER_OK;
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
static struct connection *new_connection(void) {
    struct connection *connection = ucalloc(1, sizeof(*connection));
    connection->next = display.connections;
    display.connections = connection;
    return connection;
}

static void reset(void) {
    collect_buffers();
    while (display.connections != NULL) {
        assert(display.connections->references == NULL);
        remove_connection(&display.connections);
    }
    uhashmap_destroy(&display.identifiers);
    uhashmap_destroy(&display.addresses);
    assert(display.buffers == NULL && allocated == 0);
    display = (struct display){
        .device = {.ops = &ops,
                   .info = {.renderers = renderers,
                            .renderer_count =
                                sizeof(renderers) / sizeof(renderers[0])}}};
}
static const struct aether_display_resource settings = {.width = 16,
                                                        .height = 16};
static void test_creation(int result) {
    struct connection *owner = new_connection();
    struct connection *other = new_connection();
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
    struct connection *owner = new_connection();
    struct connection *importer = new_connection();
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
    struct connection *owner = new_connection();
    struct buffer *buffer = new_buffer(owner);
    assert(create_resource_3d(owner, buffer, 1, &settings) == AETHER_OK);
    finish(AETHER_OK);
    assert(create_resource_3d(owner, buffer, 1, &settings) == AETHER_INVALID);
    blocked = true;
    assert(flush_response(owner) && owner->responding &&
           owner->references != NULL);
    blocked = false;
    assert(!flush_response(owner));
    remove_connection(&display.connections);
    reset();
}
static void test_resource_owner(void) {
    struct connection *owner = new_connection();
    struct connection *other = new_connection();
    struct buffer *buffer = new_buffer(owner);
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
    struct program_context program = {.context = 1};
    owner->program = &program;
    serve(owner, &message);
    assert(owner->stage == STAGE_RESOURCE && completion != NULL);
    poll_connection(owner);
    assert(owner->stage == STAGE_RESOURCE);
    finish(AETHER_OK);
    owner->program = NULL;
    release_buffer(owner, owner->references);
    reset();
}

static void test_retired_mapping(void) {
    struct connection *owner = new_connection();
    struct buffer *buffer = new_buffer(owner);
    buffer->host = true;
    mapped = buffer->memory;
    release_buffer(owner, owner->references);
    collect_buffers();
    assert(retired_buffers == buffer && !find_buffer(buffer->resource));
    mapped = 0;
    collect_buffers();
    assert(!retired_buffers && !display.buffers);
    reset();
}

static void test_image_in_transit(void) {
    struct connection *owner = new_connection();
    struct connection *consumer = new_connection();
    struct buffer *buffer = new_buffer(owner);
    buffer->resource3d = next_resource++;
    mapped = buffer->memory;
    release_buffer(owner, owner->references);
    collect_buffers();
    assert(!find_buffer(buffer->resource) && find_buffer_at(4096) == buffer);
    assert(retain_buffer(consumer, buffer) == AETHER_OK);
    mapped = 0;
    collect_buffers();
    assert(find_buffer(buffer->resource) && !retired_buffers);
    release_buffer(consumer, consumer->references);
    reset();
}

static void test_submission_queue(void) {
    struct connection *owner = new_connection();
    struct connection *consumer = new_connection();
    struct program_context program = {.context = 1};
    owner->program = &program;
    struct buffer *image = new_buffer(owner);
    image->producer = owner;
    image->resource3d = next_resource++;
    assert(retain_buffer(consumer, image) == AETHER_OK);
    struct buffer *cmd = allocate_buffer();
    assert(cmd);
    cmd->resource = next_resource++;
    cmd->memory = 43;
    cmd->size = 4096;
    publish_buffer(cmd);
    assert(retain_buffer(owner, cmd) == AETHER_OK);
    display.device.info.max_stream_bytes = 4096;
    struct aether_display_submit request = {.buffer = cmd->resource,
                                            .flags =
                                                AETHER_DISPLAY_SUBMIT_APPEND,
                                            .length = 128,
                                            .output = image->resource};
    struct aether_display_control read = {.operation = AETHER_DISPLAY_TRANSFER};
    struct aether_display_transfer box = {.buffer = image->resource};
    memcpy(read.arguments, &box, sizeof(box));
    memcpy(consumer->request.control, &read, sizeof(read));
    assert(!request_blocked(consumer));

    assert(device_port_open(&owner->stream.port) == AETHER_OK);
    ring.request = request;
    ring.control.fast_tail = 1;
    /* The consumer can arrive before the service has consumed any commands. */
    assert(request_blocked(consumer) && consumer->read_barrier == 1);
    collect_stream(owner);
    assert(request_blocked(consumer) && request_blocked(owner));
    submit_result = AETHER_BUSY;
    dispatch_stream(owner);
    assert(!completion && owner->stream.submitted == 0);
    submit_result = AETHER_OK;
    dispatch_stream(owner);
    assert(submitted.length == 128 && completion);
    ring.control.fast_tail = 4;
    collect_stream(owner);
    dispatch_stream(owner);
    assert(submitted.length == 128);
    assert(!contiguous(&owner->stream, &request));
    assert(owner->stream.queued == 4 && image->last_write == 4);
    finish(AETHER_OK);
    assert(request_blocked(consumer));
    dispatch_stream(owner);
    assert(submitted.offset == 128 && submitted.length == 384);
    owner->closing = true;
    assert(poll_connection(owner));
    finish(AETHER_OK);
    assert(!stream_busy(&owner->stream) && !request_blocked(consumer));
    assert(!poll_connection(owner));
    owner->program = NULL;
    release_buffer(owner, owner->references);
    release_buffer(owner, owner->references);
    assert(!image->producer);
    release_buffer(consumer, consumer->references);
    reset();
}

static void test_cpu_buffers(void) {
    struct connection *owner = new_connection();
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
    struct connection *second = new_connection();
    struct connection *first = new_connection();
    struct aether_display_control control = {.version = AETHER_DISPLAY_VERSION,
                                             .operation =
                                                 AETHER_DISPLAY_BOOT_ACCESS};
    struct aether_message message = {.control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    serve(first, &message);
    assert(first->last_status == AETHER_NOT_SUPPORTED && boot_changes == 0);
    display.device.info.boot_framebuffer = true;
    first->role = AETHER_DISPLAY_MASTER;
    serve(first, &message);
    assert(first->last_status == AETHER_NOT_SUPPORTED && boot_changes == 0);
    first->role = AETHER_DISPLAY_CONSOLE;
    serve(first, &message);
    assert(first->last_status == AETHER_OK && !boot_enabled &&
           boot_changes == 1);
    serve(first, &message);
    serve(second, &message);
    assert(display.boot_holds == 2 && boot_changes == 1);
    remove_connection(&display.connections);
    assert(display.boot_holds == 1 && !boot_enabled);
    remove_connection(&display.connections);
    assert(display.boot_holds == 0 && boot_enabled && boot_changes == 2);
    control.arguments[0] = 2;
    first = new_connection();
    memcpy(message.control, &control, sizeof(control));
    serve(first, &message);
    assert(first->last_status == AETHER_INVALID && boot_changes == 2);
    assert(set_boot_access(first, false) == AETHER_OK);
    assert(set_boot_access(first, true) == AETHER_OK);
    assert(display.boot_holds == 0 && boot_enabled && boot_changes == 4);
    assert(set_boot_access(first, false) == AETHER_OK);
    display.retiring = true;
    assert(set_boot_access(first, true) == AETHER_CLOSED);
    remove_connection(&display.connections);
    assert(display.boot_holds == 0 && !boot_enabled && boot_changes == 5);
    reset();
}

static void test_context_lifetime(void) {
    for (unsigned int identity = 1; identity <= 32; ++identity) {
        struct connection *owner = new_connection();
        owner->identity = identity;
        assert(ensure_context(owner) == identity);
    }
    struct connection *owner = display.connections->next;
    struct connection *alias = new_connection();
    alias->identity = owner->identity;
    uint32_t shared = ensure_context(owner);
    assert(ensure_context(alias) == shared && contexts == 32);
    struct connection *different = new_connection();
    different->identity = owner->identity;
    different->renderer = renderers[1].id;
    assert(ensure_context(different) != shared && contexts == 33);
    remove_connection(&display.connections);
    struct connection *independent = new_connection();
    independent->identity = owner->identity;
    independent->role = AETHER_DISPLAY_RENDER;
    assert(ensure_context(independent) != shared && contexts == 33);
    assert(!may_take_screen(independent) && !may_present(independent));
    remove_connection(&display.connections);
    remove_connection(&display.connections->next->next);
    assert(ensure_context(alias) == shared && contexts == 32);
    remove_connection(&display.connections);
    assert(contexts == 31);
    assert(ensure_context(new_connection()) == shared && contexts == 32);
    reset();
    assert(contexts == 0);
}

int main(void) {
    reset();
    test_context_lifetime();
    test_creation(AETHER_OK);
    test_creation(AETHER_FAULT);
    test_import_failure();
    test_backpressure();
    test_resource_owner();
    struct connection *owner = new_connection();
    struct buffer *buffer = new_buffer(owner);
    submit_result = AETHER_BUSY;
    assert(create_resource_3d(owner, buffer, 1, &settings) == AETHER_BUSY);
    assert(!buffer->creating && buffer->references == 1);
    assert(owner->stage == STAGE_IDLE && owner->pending_buffer == NULL);
    release_buffer(owner, owner->references);
    reset();
    assert(handles == 6);
    test_retired_mapping();
    test_image_in_transit();
    test_submission_queue();
    test_cpu_buffers();
    test_boot_access();
    puts("Display asynchronous lifetime PASS");
    return 0;
}
