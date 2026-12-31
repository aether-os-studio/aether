#include <aether/ddi.h>
#include "gpu.h"
#include "device.h"
#include <aether/string.h>
#include <aether/umalloc.h>

#define TEXT_LIMIT 256U
#define VIRGL_CONTEXT_ID 1U
#define VIRGL_PROBE_SIDE 64U
#define VIRGL_PROBE_BYTES ((size_t)VIRGL_PROBE_SIDE * VIRGL_PROBE_SIDE * 4U)
#define VIRGL_PROBE_FIRST 0x5aU
#define VIRGL_PROBE_SECOND 0xa5U
#define GPU_EVENTS_READ 0U
#define GPU_EVENTS_CLEAR 4U
#define GPU_EVENT_DISPLAY 1U

struct exchange {
    bool done;
    int result;
    uint32_t length, answered;
    uint8_t response[VIRTIO_GPU_RESPONSE_CAPACITY];
};
struct callback {
    bool active;
    uint32_t command;
    display_complete complete;
    void *context;
};
struct host_range {
    struct host_range *next;
    uint64_t offset, size;
    uint32_t resource;
};

struct virtio_display {
    struct virtio_shared_region aperture;
    struct host_range *ranges;
    struct virtio_gpu gpu;
    struct exchange exchange;
    struct callback callbacks[VIRTIO_GPU_SLOTS];
    struct {
        struct virtio_gpu_resource_attach_backing command;
        struct virtio_gpu_memory_entry entries[VIRTIO_GPU_BACKING_ENTRIES];
    } backing;
    struct display_device_info info;
    struct display_mode *modes;
    bool modes_valid;
    uint64_t fence;
};
static void log_text(enum aether_log_level level, const char *text,
                     size_t length) {
    (void)aether_log_print(level, text, length);
}

static size_t put_text(char *out, size_t at, const char *text) {
    size_t length = strlen(text);
    memcpy(out + at, text, length);
    return at + length;
}

static size_t put_decimal(char *out, size_t at, uint64_t value) {
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (value % 10));
        value /= 10;
    } while (value != 0);
    while (count != 0)
        out[at++] = digits[--count];
    return at;
}

static void log_value(const char *name, uint64_t value) {
    char line[TEXT_LIMIT];
    size_t at = put_text(line, 0, "display: ");
    at = put_text(line, at, name);
    at = put_decimal(line, at, value);
    line[at++] = '\n';
    log_text(AETHER_LOG_INFO, line, at);
}

static void log_failure(const char *step, int result) {
    char line[TEXT_LIMIT];
    size_t at = put_text(line, 0, "display: ");
    at = put_text(line, at, step);
    at = put_text(line, at, " failed (");
    if (result < 0)
        at = put_text(line, at, "-");
    at = put_decimal(
        line, at, (uint64_t)(result < 0 ? -(int64_t)result : (int64_t)result));
    at = put_text(line, at, ")\n");
    log_text(AETHER_LOG_ERROR, line, at);
}

static const char *error_name(uint32_t type) {
    switch (type) {
    case VIRTIO_GPU_RESP_ERR_UNSPEC:
        return "unspecified";
    case VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY:
        return "out of device memory";
    case VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID:
        return "unknown scanout";
    case VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID:
        return "unknown resource";
    case VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID:
        return "unknown context";
    case VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER:
        return "bad parameters";
    default:
        return NULL;
    }
}

static const char *command_name(uint32_t type) {
    switch (type) {
    case VIRTIO_GPU_CMD_GET_DISPLAY_INFO:
        return "GET_DISPLAY_INFO";
    case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D:
        return "RESOURCE_CREATE_2D";
    case VIRTIO_GPU_CMD_RESOURCE_UNREF:
        return "RESOURCE_UNREF";
    case VIRTIO_GPU_CMD_SET_SCANOUT:
        return "SET_SCANOUT";
    case VIRTIO_GPU_CMD_RESOURCE_FLUSH:
        return "RESOURCE_FLUSH";
    case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D:
        return "TRANSFER_TO_HOST_2D";
    case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING:
        return "RESOURCE_ATTACH_BACKING";
    default:
        return NULL;
    }
}

static uint32_t answered_type(const void *response, uint32_t length) {
    if (length < sizeof(struct virtio_gpu_ctrl_hdr))
        return 0;
    return ((const struct virtio_gpu_ctrl_hdr *)response)->type;
}

static void log_refusal(uint32_t command, uint32_t answered) {
    char line[TEXT_LIMIT];
    size_t at = put_text(line, 0, "display: device refused ");
    const char *name = command_name(command);
    if (name != NULL)
        at = put_text(line, at, name);
    else
        at = put_decimal(line, at, command);
    at = put_text(line, at, " (");
    name = error_name(answered);
    if (name != NULL)
        at = put_text(line, at, name);
    else
        at = put_decimal(line, at, answered);
    at = put_text(line, at, ")\n");
    log_text(AETHER_LOG_ERROR, line, at);
}

static void exchange_complete(void *context, int result, const void *response,
                              uint32_t length) {
    struct exchange *exchange = context;
    exchange->result = result;
    exchange->length = length;
    exchange->answered = answered_type(response, length);
    if (result == AETHER_OK && length <= sizeof(exchange->response))
        memcpy(exchange->response, response, length);
    exchange->done = true;
}

static int run_now(struct virtio_display *state, const void *command,
                   uint32_t length, uint32_t type) {
    state->exchange.done = false;
    state->exchange.result = AETHER_OK;
    state->exchange.length = 0;
    state->exchange.answered = 0;
    int result = virtio_gpu_submit(&state->gpu, exchange_complete,
                                   &state->exchange, command, length, type);
    if (result != AETHER_OK)
        return result;
    while (!state->exchange.done) {
        result = virtio_gpu_poll(&state->gpu);
        if (result != AETHER_OK)
            return result;
        (void)aether_yield();
    }
    /* The command's own type and not the one it was waiting for. */
    if (state->exchange.result != AETHER_OK)
        log_refusal(answered_type(command, length), state->exchange.answered);
    return state->exchange.result;
}

static bool device_format(uint32_t format, uint32_t *out) {
    switch (format) {
    case AETHER_DISPLAY_FORMAT_XRGB8888:
        *out = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
        return true;
    case AETHER_DISPLAY_FORMAT_ARGB8888:
        *out = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
        return true;
    case AETHER_DISPLAY_FORMAT_ABGR8888:
        *out = VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM;
        return true;
    case AETHER_DISPLAY_FORMAT_XBGR8888:
        *out = VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM;
        return true;
    default:
        return false;
    }
}

/* Tell the device where a resource's bytes are: one entry for every run the
 * memory is made of, which is one entry for an object the machine could find in
 * one piece and more than one for a screenful it could not. */
static int prepare_backing(struct virtio_display *state, uint32_t resource,
                           uint32_t context, aether_handle_t memory,
                           size_t size, uint32_t *command_length) {
    uint64_t left = size;
    uint32_t entries = 0;
    for (uint32_t index = 0; left != 0; ++index) {
        struct aether_dma_run run;
        if (entries == VIRTIO_GPU_BACKING_ENTRIES ||
            aether_dma_run(memory, index, &run) != AETHER_OK)
            break;
        uint64_t length = run.length < left ? run.length : left;
        if (length > UINT32_MAX)
            length = UINT32_MAX;
        if (length == 0)
            break;
        state->backing.entries[entries] = (struct virtio_gpu_memory_entry){
            .address = run.address, .length = (uint32_t)length};
        left -= length;
        ++entries;
    }
    if (left != 0 || entries == 0)
        return left != 0 ? AETHER_LIMIT : AETHER_FAULT;
    state->backing.command = (struct virtio_gpu_resource_attach_backing){
        .header = {.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING,
                   .context = context},
        .resource = resource,
        .entries = entries};
    *command_length =
        (uint32_t)(sizeof(struct virtio_gpu_resource_attach_backing) +
                   (size_t)entries * sizeof(struct virtio_gpu_memory_entry));
    return AETHER_OK;
}

static int attach_backing(struct virtio_display *state, uint32_t resource,
                          uint32_t context, aether_handle_t memory,
                          size_t size) {
    uint32_t length;
    int result =
        prepare_backing(state, resource, context, memory, size, &length);
    return result == AETHER_OK ? run_now(state, &state->backing, length,
                                         VIRTIO_GPU_RESP_OK_NODATA)
                               : result;
}

static uint32_t make_context(struct virtio_display *state, uint32_t number,
                             uint32_t renderer) {
    static const char name[] = "aether";
    struct virtio_gpu_context_create create = {
        .header = {.type = VIRTIO_GPU_CMD_CTX_CREATE, .context = number},
        /* The name is a length and then the bytes, which is the kernel's own
           arrangement: `nlen` is the length without the terminator, and a
           context that leaves it zero is unnamed rather than broken. */
        .nlen = sizeof(name) - 1U,
        .context_init = state->gpu.context_init ? renderer : 0};
    for (size_t letter = 0; letter < sizeof(name); ++letter)
        create.name[letter] = name[letter];
    return run_now(state, &create, sizeof(create), VIRTIO_GPU_RESP_OK_NODATA) ==
                   AETHER_OK
               ? number
               : 0U;
}

/* Verify uploads, downloads and the command stream before advertising Virgl. */
static int virgl_probe(struct virtio_display *state) {
    struct virtio_gpu_resource_create_3d create = {
        .header = {.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_3D,
                   .context = VIRGL_CONTEXT_ID},
        .resource = UINT32_MAX,
        .target = VIRGL_TARGET_2D,
        .format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM,
        .bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW,
        .width = VIRGL_PROBE_SIDE,
        .height = VIRGL_PROBE_SIDE,
        .depth = 1,
        .array_size = 1};
    int result =
        run_now(state, &create, sizeof(create), VIRTIO_GPU_RESP_OK_NODATA);
    if (result != AETHER_OK)
        return result;
    aether_handle_t memory = 0;
    uintptr_t mapping = 0;
    struct virtio_gpu_resource_unref destroy;
    int64_t allocated =
        ddi_dma_create(state->gpu.transport.device, VIRGL_PROBE_BYTES);
    if (allocated < 0) {
        result = (int)allocated;
        goto cleanup;
    }
    memory = (aether_handle_t)allocated;
    result = attach_backing(state, create.resource, VIRGL_CONTEXT_ID, memory,
                            VIRGL_PROBE_BYTES);
    if (result != AETHER_OK)
        goto cleanup;
    struct virtio_gpu_context_resource attach = {
        .header = {.type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
                   .context = VIRGL_CONTEXT_ID},
        .resource = create.resource};
    result = run_now(state, &attach, sizeof(attach), VIRTIO_GPU_RESP_OK_NODATA);
    if (result != AETHER_OK)
        goto cleanup;
    int64_t mapped = aether_map_any(0, memory, 0, VIRGL_PROBE_BYTES,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapped < 0) {
        result = (int)mapped;
        goto cleanup;
    }
    mapping = (uintptr_t)mapped;
    uint8_t *bytes = (void *)mapping;
    for (size_t index = 0; index < VIRGL_PROBE_BYTES; ++index)
        bytes[index] =
            (index & 1U) != 0 ? VIRGL_PROBE_SECOND : VIRGL_PROBE_FIRST;
    struct virtio_gpu_transfer_host_3d transfer = {
        .header = {.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D},
        .box = {.width = VIRGL_PROBE_SIDE,
                .height = VIRGL_PROBE_SIDE,
                .depth = 1},
        .resource = create.resource,
        .stride = VIRGL_PROBE_SIDE * 4U,
        .layer_stride = VIRGL_PROBE_BYTES};
    result =
        run_now(state, &transfer, sizeof(transfer), VIRTIO_GPU_RESP_OK_NODATA);
    if (result != AETHER_OK)
        goto cleanup;
    memset(bytes, 0, VIRGL_PROBE_BYTES);
    transfer.header.type = VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D;
    result =
        run_now(state, &transfer, sizeof(transfer), VIRTIO_GPU_RESP_OK_NODATA);
    if (result != AETHER_OK)
        goto cleanup;
    for (size_t index = 0; index < VIRGL_PROBE_BYTES; ++index) {
        uint8_t expected =
            (index & 1U) != 0 ? VIRGL_PROBE_SECOND : VIRGL_PROBE_FIRST;
        if (bytes[index] != expected) {
            result = AETHER_FAULT;
            goto cleanup;
        }
    }
    struct {
        struct virtio_gpu_cmd_submit command;
        uint32_t stream;
    } submit = {.command = {.header = {.type = VIRTIO_GPU_CMD_SUBMIT_3D,
                                       .context = VIRGL_CONTEXT_ID},
                            .size = sizeof(uint32_t)},
                .stream = VIRGL_CMD0(VIRGL_CCMD_NOP, VIRGL_OBJECT_NULL, 0)};
    result = run_now(state, &submit, sizeof(submit), VIRTIO_GPU_RESP_OK_NODATA);
cleanup:
    /* Unref before releasing DMA: the host must stop referring to its backing.
     */
    destroy = (struct virtio_gpu_resource_unref){
        .header = {.type = VIRTIO_GPU_CMD_RESOURCE_UNREF},
        .resource = create.resource};
    int removed =
        run_now(state, &destroy, sizeof(destroy), VIRTIO_GPU_RESP_OK_NODATA);
    if (result == AETHER_OK)
        result = removed;
    if (mapping != 0)
        (void)aether_unmap(0, mapping, VIRGL_PROBE_BYTES);
    if (memory != 0)
        (void)aether_destroy_handle(memory);
    return result;
}

static bool probe_virgl(struct virtio_display *state) {
    if (!make_context(state, VIRGL_CONTEXT_ID, VIRTIO_GPU_CAPSET_VIRGL))
        return false;
    bool ok = virgl_probe(state) == AETHER_OK;
    struct virtio_gpu_context_destroy destroy = {
        .header = {.type = VIRTIO_GPU_CMD_CTX_DESTROY,
                   .context = VIRGL_CONTEXT_ID}};
    return !run_now(state, &destroy, sizeof(destroy),
                    VIRTIO_GPU_RESP_OK_NODATA) &&
           ok;
}

static int describe_renderers(struct virtio_display *state) {
    if (!state->gpu.virgl)
        return AETHER_OK;
    bool probed = false, usable = false;
    for (uint32_t index = 0; index < state->gpu.capsets; ++index) {
        struct virtio_gpu_get_capset_info query = {
            .header = {.type = VIRTIO_GPU_CMD_GET_CAPSET_INFO},
            .capset_index = index};
        struct virtio_gpu_resp_capset_info info;
        if (run_now(state, &query, sizeof(query),
                    VIRTIO_GPU_RESP_OK_CAPSET_INFO) ||
            state->exchange.length < sizeof(info))
            continue;
        memcpy(&info, state->exchange.response, sizeof(info));
        uint32_t id = info.capset_id;
        size_t header = sizeof(struct virtio_gpu_ctrl_hdr);
        if (!info.capset_max_size ||
            info.capset_max_size > sizeof(state->exchange.response) - header)
            continue;
        if (id == VIRTIO_GPU_CAPSET_VIRGL || id == VIRTIO_GPU_CAPSET_VIRGL2) {
            if (!probed) {
                usable = probe_virgl(state);
                probed = true;
            }
            if (!usable)
                continue;
        } else if (id != VIRTIO_GPU_CAPSET_VENUS || !state->aperture.device ||
                   !state->gpu.context_init || !state->gpu.blobs) {
            continue;
        }
        struct virtio_gpu_get_capset request = {
            .header = {.type = VIRTIO_GPU_CMD_GET_CAPSET},
            .capset_id = id,
            .capset_version = info.capset_max_version};
        if (run_now(state, &request, sizeof(request),
                    VIRTIO_GPU_RESP_OK_CAPSET) ||
            state->exchange.length != header + info.capset_max_size)
            continue;
        size_t count = state->info.renderer_count;
        if (count >= SIZE_MAX / sizeof(struct display_renderer))
            return AETHER_LIMIT;
        struct display_renderer *list =
            urealloc(state->info.renderers, (count + 1) * sizeof(*list));
        if (!list)
            return AETHER_NO_MEMORY;
        state->info.renderers = list;
        size_t length = (info.capset_max_size + AETHER_PAGE_SIZE - 1) &
                        ~(AETHER_PAGE_SIZE - 1);
        int64_t handle =
            aether_memory_create(length, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (handle < 0)
            return (int)handle;
        int result = aether_memory_write((aether_handle_t)handle, 0,
                                         state->exchange.response + header,
                                         info.capset_max_size);
        if (result) {
            aether_destroy_handle((aether_handle_t)handle);
            return result;
        }
        list[count] =
            (struct display_renderer){.id = id,
                                      .version = info.capset_max_version,
                                      .bytes = info.capset_max_size,
                                      .description = (aether_handle_t)handle,
                                      .mapped = length};
        state->info.renderer_count++;
        log_value("renderer capset ", id);
    }
    if (usable) {
        static const char ready[] = "display: virgl renderer ready\n";
        log_text(AETHER_LOG_INFO, ready, sizeof(ready) - 1);
    }
    return AETHER_OK;
}

static void copy_field(char *out, size_t room, const char *text) {
    size_t at = 0;
    while (at + 1U < room && text[at] != 0) {
        out[at] = text[at];
        ++at;
    }
    out[at] = 0;
}

static const char device_name[] = "virtio_gpu";
static const char device_date[] = "20260101";
static const char device_description[] = "Aether virtio-gpu driver";
static void build_identity(struct virtio_display *state,
                           struct aether_display_identity *identity) {
    *identity = (struct aether_display_identity){0};
    copy_field(identity->name, sizeof(identity->name), device_name);
    copy_field(identity->date, sizeof(identity->date), device_date);
    copy_field(identity->description, sizeof(identity->description),
               device_description);
    const struct virtio_transport *transport = &state->gpu.transport;
    if (!transport->pci)
        return;
    identity->pci = 1;
    identity->segment = transport->pci_segment;
    identity->bus = transport->pci_bus;
    identity->slot = transport->pci_slot;
    identity->function = transport->pci_function;
    identity->revision = transport->pci_revision;
    identity->vendor = transport->pci_vendor;
    identity->device = transport->pci_device;
    identity->subsystem_vendor = transport->pci_subsystem_vendor;
    identity->subsystem_device = transport->pci_subsystem_device;
}

static void completed(void *opaque, int result, const void *response,
                      uint32_t length) {
    struct callback *request = opaque;
    display_complete complete = request->complete;
    void *context = request->context;
    uint32_t command = request->command;
    request->active = false;
    if (result != AETHER_OK)
        log_refusal(command, answered_type(response, length));
    complete(context, result);
}

static int submit_async(struct virtio_display *state, const void *command,
                        uint32_t length, aether_handle_t memory,
                        uint64_t offset, uint32_t bytes,
                        display_complete complete, void *context) {
    if (complete == NULL)
        return AETHER_INVALID;
    struct callback *request = NULL;
    for (unsigned int slot = 0; slot < VIRTIO_GPU_SLOTS; ++slot) {
        if (!state->callbacks[slot].active) {
            request = &state->callbacks[slot];
            break;
        }
    }
    if (request == NULL)
        return AETHER_BUSY;
    *request = (struct callback){.active = true,
                                 .command = answered_type(command, length),
                                 .complete = complete,
                                 .context = context};
    int result =
        memory == 0
            ? virtio_gpu_submit(&state->gpu, completed, request, command,
                                length, VIRTIO_GPU_RESP_OK_NODATA)
            : virtio_gpu_submit_memory(&state->gpu, completed, request, command,
                                       length, memory, offset, bytes,
                                       VIRTIO_GPU_RESP_OK_NODATA);
    if (result != AETHER_OK)
        request->active = false;
    return result;
}

static struct virtio_gpu_rect rectangle(const struct display_rect *rect) {
    return (struct virtio_gpu_rect){.x = rect->x,
                                    .y = rect->y,
                                    .width = rect->width,
                                    .height = rect->height};
}

static int device_poll(void *opaque) {
    struct virtio_display *state = opaque;
    return virtio_gpu_poll(&state->gpu);
}

static bool device_pending(const void *opaque) {
    const struct virtio_display *state = opaque;
    return state->gpu.available != state->gpu.used;
}

static void device_stop(void *opaque) {
    struct virtio_display *state = opaque;
    virtio_gpu_stop(&state->gpu);
    for (size_t i = 0; i < state->info.renderer_count; ++i)
        aether_destroy_handle(state->info.renderers[i].description);
    ufree(state->info.renderers);
    while (state->ranges) {
        struct host_range *r = state->ranges;
        state->ranges = r->next;
        ufree(r);
    }
    if (state->aperture.device)
        aether_destroy_handle(state->aperture.device);
    ufree(state->modes);
    ufree(state);
}

static int device_mode(void *opaque, uint32_t output,
                       struct display_mode *mode) {
    struct virtio_display *state = opaque;
    if (mode == NULL || output >= state->gpu.scanouts)
        return AETHER_INVALID;
    struct virtio_transport *transport = &state->gpu.transport;
    uint32_t events = transport->ops->config(transport, GPU_EVENTS_READ);
    if ((events & GPU_EVENT_DISPLAY) != 0) {
        state->modes_valid = false;
        transport->ops->set_config(transport, GPU_EVENTS_CLEAR,
                                   GPU_EVENT_DISPLAY);
    }
    if (state->modes_valid) {
        *mode = state->modes[output];
        return AETHER_OK;
    }
    struct virtio_gpu_ctrl_hdr command = {.type =
                                              VIRTIO_GPU_CMD_GET_DISPLAY_INFO};
    int result = run_now(state, &command, sizeof(command),
                         VIRTIO_GPU_RESP_OK_DISPLAY_INFO);
    if (result != AETHER_OK)
        return result;
    if (state->exchange.length < sizeof(struct virtio_gpu_resp_display_info))
        return AETHER_FAULT;
    const struct virtio_gpu_resp_display_info *info =
        (const void *)state->exchange.response;
    if (state->modes == NULL)
        state->modes = ucalloc(state->gpu.scanouts, sizeof(*state->modes));
    for (uint32_t index = 0; index < state->gpu.scanouts; ++index) {
        struct display_mode current = {
            .enabled = info->modes[index].enabled != 0,
            .width = info->modes[index].rect.width,
            .height = info->modes[index].rect.height};
        if (state->modes != NULL)
            state->modes[index] = current;
        if (index == output)
            *mode = current;
    }
    state->modes_valid = state->modes != NULL;
    return AETHER_OK;
}

static int64_t device_memory(void *opaque, size_t size, bool contiguous) {
    struct virtio_display *state = opaque;
    return contiguous ? ddi_dma_create(state->gpu.transport.device, size)
                      : ddi_dma_create_runs(state->gpu.transport.device, size);
}

static int device_create_2d(void *opaque, uint32_t resource, uint32_t format,
                            uint32_t width, uint32_t height) {
    struct virtio_display *state = opaque;
    uint32_t device_format_id;
    if (!device_format(format, &device_format_id))
        return AETHER_NOT_SUPPORTED;
    if (resource == 0 || width == 0 || height == 0 ||
        width > state->info.max_buffer_width ||
        height > state->info.max_buffer_height)
        return AETHER_INVALID;
    struct virtio_gpu_resource_create_2d command = {
        .header = {.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D},
        .resource = resource,
        .format = device_format_id,
        .width = width,
        .height = height};
    return run_now(state, &command, sizeof(command), VIRTIO_GPU_RESP_OK_NODATA);
}

static int device_backing(void *opaque, uint32_t resource, uint32_t context,
                          aether_handle_t memory, size_t size) {
    return attach_backing(opaque, resource, context, memory, size);
}

static int device_destroy(void *opaque, uint32_t resource) {
    struct virtio_display *state = opaque;
    struct host_range **at = &state->ranges;
    while (*at && (*at)->resource != resource)
        at = &(*at)->next;
    struct virtio_gpu_resource_unref command = {.resource = resource};
    if (*at) {
        command.header.type = VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB;
        int status = run_now(state, &command, sizeof(command),
                             VIRTIO_GPU_RESP_OK_NODATA);
        if (status)
            return status;
        struct host_range *range = *at;
        *at = range->next;
        ufree(range);
    }
    command.header.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
    return run_now(state, &command, sizeof(command), VIRTIO_GPU_RESP_OK_NODATA);
}

/* Find a page-aligned hole in the host-visible BAR. The client receives
 * only the slice occupied by this resource. A failed device unmap retains
 * the reservation so an offset can never alias a live allocation. */
static int map_host_resource(struct virtio_display *state, uint32_t resource,
                             uint64_t size, aether_handle_t *memory) {
    struct host_range **at = &state->ranges;
    uint64_t offset = 0;
    while (*at && (*at)->offset - offset < size) {
        offset = (*at)->offset + (*at)->size;
        at = &(*at)->next;
    }
    if (size > state->aperture.size - offset)
        return AETHER_NO_MEMORY;
    struct host_range *range = umalloc(sizeof(*range));
    if (!range)
        return AETHER_NO_MEMORY;
    struct virtio_gpu_map_blob map = {
        .header = {.type = VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB},
        .resource = resource,
        .offset = offset};
    int status = run_now(state, &map, sizeof(map), VIRTIO_GPU_RESP_OK_MAP_INFO);
    if (status) {
        ufree(range);
        return status;
    }
    *range = (struct host_range){
        .next = *at, .offset = offset, .size = size, .resource = resource};
    *at = range;
    uint32_t cache = 0;
    size_t header = sizeof(struct virtio_gpu_ctrl_hdr);
    if (state->exchange.length < header + sizeof(cache))
        return AETHER_FAULT;
    memcpy(&cache, state->exchange.response + header, sizeof(cache));
    uint32_t mode;
    switch (cache & VIRTIO_GPU_MAP_CACHE_MASK) {
    case VIRTIO_GPU_MAP_CACHE_CACHED:
        mode = AETHER_SLICE_CACHED;
        break;
    case VIRTIO_GPU_MAP_CACHE_WC:
        mode = AETHER_SLICE_WRITE_COMBINE;
        break;
    case VIRTIO_GPU_MAP_CACHE_UNCACHED:
    default:
        mode = AETHER_SLICE_UNCACHED;
        break;
    }
    int64_t handle = aether_device_slice(
        state->aperture.device, state->aperture.offset + offset, size,
        AETHER_PROT_READ | AETHER_PROT_WRITE, mode);
    if (handle < 0)
        return (int)handle;
    *memory = (aether_handle_t)handle;
    return AETHER_OK;
}

static int device_allocate(void *opaque, uint32_t context, uint32_t resource,
                           const struct aether_display_allocation *settings,
                           aether_handle_t *memory) {
    struct virtio_display *state = opaque;
    if (!state->gpu.blobs || !state->aperture.device)
        return AETHER_NOT_SUPPORTED;
    struct virtio_gpu_create_blob request = {
        .header = {.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB,
                   .context = context},
        .resource = resource,
        .memory = VIRTIO_GPU_BLOB_MEM_HOST3D,
        .flags = settings->flags,
        .token = settings->token,
        .size = settings->size};
    int result =
        run_now(state, &request, sizeof(request), VIRTIO_GPU_RESP_OK_NODATA);
    if (result)
        return result;
    struct virtio_gpu_context_resource attach = {
        .header = {.type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
                   .context = context},
        .resource = resource};
    result = run_now(state, &attach, sizeof(attach), VIRTIO_GPU_RESP_OK_NODATA);
    if (!result && (settings->flags & AETHER_DISPLAY_MAPPABLE))
        result = map_host_resource(state, resource, settings->size, memory);
    if (result)
        device_destroy(state, resource);
    return result;
}

static int device_upload(void *opaque, uint32_t resource,
                         const struct display_rect *rect, uint64_t offset,
                         display_complete complete, void *context) {
    if (rect == NULL)
        return AETHER_INVALID;
    struct virtio_gpu_transfer_to_host_2d command = {
        .header = {.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D},
        .rect = rectangle(rect),
        .offset = offset,
        .resource = resource};
    return submit_async(opaque, &command, sizeof(command), 0, 0, 0, complete,
                        context);
}

static int device_scanout(void *opaque, uint32_t output, uint32_t resource,
                          const struct display_rect *rect,
                          display_complete complete, void *context) {
    if (rect == NULL)
        return AETHER_INVALID;
    struct virtio_gpu_set_scanout command = {
        .header = {.type = VIRTIO_GPU_CMD_SET_SCANOUT},
        .rect = rectangle(rect),
        .scanout = output,
        .resource = resource};
    if (complete == NULL)
        return run_now(opaque, &command, sizeof(command),
                       VIRTIO_GPU_RESP_OK_NODATA);
    return submit_async(opaque, &command, sizeof(command), 0, 0, 0, complete,
                        context);
}

static int device_flush(void *opaque, uint32_t resource,
                        const struct display_rect *rect,
                        display_complete complete, void *context) {
    if (rect == NULL)
        return AETHER_INVALID;
    struct virtio_gpu_resource_flush command = {
        .header = {.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH},
        .rect = rectangle(rect),
        .resource = resource};
    return submit_async(opaque, &command, sizeof(command), 0, 0, 0, complete,
                        context);
}

static int device_context_create(void *opaque, uint32_t context,
                                 uint32_t renderer) {
    struct virtio_display *state = opaque;
    if (!state->gpu.virgl)
        return AETHER_NOT_SUPPORTED;
    return make_context(state, context, renderer) != 0 ? AETHER_OK
                                                       : AETHER_NOT_SUPPORTED;
}

static int device_context_destroy(void *opaque, uint32_t context) {
    struct virtio_gpu_context_destroy command = {
        .header = {.type = VIRTIO_GPU_CMD_CTX_DESTROY, .context = context}};
    return run_now(opaque, &command, sizeof(command),
                   VIRTIO_GPU_RESP_OK_NODATA);
}

static int device_context_attach(void *opaque, uint32_t context,
                                 uint32_t resource, display_complete complete,
                                 void *argument) {
    struct virtio_gpu_context_resource command = {
        .header = {.type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
                   .context = context},
        .resource = resource};
    return submit_async(opaque, &command, sizeof(command), 0, 0, 0, complete,
                        argument);
}

enum creation_stage {
    CREATE_RESOURCE,
    ATTACH_BACKING,
    ATTACH_CONTEXT,
    CLEANUP
};

struct creation {
    struct virtio_display *state;
    uint32_t context, resource;
    aether_handle_t memory;
    size_t size;
    enum creation_stage stage;
    int failure;
    display_complete complete;
    void *argument;
};

static void creation_finish(struct creation *creation, int result) {
    display_complete complete = creation->complete;
    void *argument = creation->argument;
    ufree(creation);
    complete(argument, result);
}

static void creation_done(void *opaque, int result) {
    struct creation *creation = opaque;
    if (creation->stage == CLEANUP) {
        creation_finish(creation, creation->failure);
        return;
    }
    if (result != AETHER_OK) {
        if (creation->stage == CREATE_RESOURCE) {
            creation_finish(creation, result);
            return;
        }
        creation->failure = result;
        creation->stage = CLEANUP;
        struct virtio_gpu_resource_unref command = {
            .header = {.type = VIRTIO_GPU_CMD_RESOURCE_UNREF},
            .resource = creation->resource};
        if (submit_async(creation->state, &command, sizeof(command), 0, 0, 0,
                         creation_done, creation) != AETHER_OK)
            creation_finish(creation, result);
        return;
    }
    if (creation->stage == ATTACH_CONTEXT) {
        creation_finish(creation, AETHER_OK);
        return;
    }
    if (creation->stage == CREATE_RESOURCE) {
        uint32_t length;
        creation->stage = ATTACH_BACKING;
        result = prepare_backing(creation->state, creation->resource,
                                 creation->context, creation->memory,
                                 creation->size, &length);
        if (result == AETHER_OK)
            result = submit_async(creation->state, &creation->state->backing,
                                  length, 0, 0, 0, creation_done, creation);
    } else {
        creation->stage = ATTACH_CONTEXT;
        result =
            device_context_attach(creation->state, creation->context,
                                  creation->resource, creation_done, creation);
    }
    if (result != AETHER_OK)
        creation_done(creation, result);
}

static int device_create_3d(void *opaque, uint32_t context, uint32_t resource,
                            const struct aether_display_resource *settings,
                            aether_handle_t memory, size_t size,
                            display_complete complete, void *argument) {
    if (settings == NULL || memory == 0 || size == 0 || complete == NULL)
        return AETHER_INVALID;
    struct virtio_gpu_resource_create_3d command = {
        .header = {.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_3D,
                   .context = context},
        .resource = resource,
        .target = settings->target,
        .format = settings->format,
        .bind = settings->bind,
        .width = settings->width,
        .height = settings->height,
        .depth = settings->depth != 0 ? settings->depth : 1,
        .array_size = settings->array_size != 0 ? settings->array_size : 1,
        .last_level = settings->last_level,
        .samples = settings->nr_samples,
        .flags = settings->flags};
    struct creation *creation = ucalloc(1, sizeof(*creation));
    if (creation == NULL)
        return AETHER_NO_MEMORY;
    *creation = (struct creation){.state = opaque,
                                  .context = context,
                                  .resource = resource,
                                  .memory = memory,
                                  .size = size,
                                  .complete = complete,
                                  .argument = argument};
    int result = submit_async(opaque, &command, sizeof(command), 0, 0, 0,
                              creation_done, creation);
    if (result != AETHER_OK)
        ufree(creation);
    return result;
}

static int device_transfer(void *opaque, uint32_t resource,
                           const struct aether_display_transfer *settings,
                           uint32_t stride, uint32_t layer_stride,
                           display_complete complete, void *context) {
    if (settings == NULL || (settings->direction != AETHER_DISPLAY_TO_HOST &&
                             settings->direction != AETHER_DISPLAY_FROM_HOST))
        return AETHER_INVALID;
    /* Virtio transfers are device-wide: a context in this header would make
     * the host acknowledge the command without moving the resource's bytes. */
    struct virtio_gpu_transfer_host_3d command = {
        .header = {.type = settings->direction == AETHER_DISPLAY_TO_HOST
                               ? VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D
                               : VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D},
        .box = {.x = settings->x,
                .y = settings->y,
                .z = settings->z,
                .width = settings->w,
                .height = settings->h,
                .depth = settings->d},
        .offset = settings->offset,
        .resource = resource,
        .level = settings->level,
        .stride = stride,
        .layer_stride = layer_stride};
    return submit_async(opaque, &command, sizeof(command), 0, 0, 0, complete,
                        context);
}

static int device_submit(void *opaque, uint32_t renderer_context,
                         aether_handle_t memory,
                         const struct aether_display_submit *settings,
                         display_complete complete, void *context) {
    struct virtio_display *state = opaque;
    if (settings->timeline > UINT8_MAX)
        return AETHER_INVALID;
    bool fence = (settings->flags & AETHER_DISPLAY_SUBMIT_FENCE) != 0;
    uint32_t flags = fence ? VIRTIO_GPU_FLAG_FENCE : 0;
    if (settings->timeline)
        flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
    struct virtio_gpu_cmd_submit command = {
        .header = {.type = VIRTIO_GPU_CMD_SUBMIT_3D,
                   .flags = flags,
                   .fence_id = fence ? ++state->fence : 0,
                   .context = renderer_context,
                   .ring_idx = (uint8_t)settings->timeline},
        .size = settings->length};
    return submit_async(opaque, &command, sizeof(command),
                        settings->length ? memory : 0, settings->offset,
                        settings->length, complete, context);
}

static const struct display_device_ops operations = {
    .poll = device_poll,
    .pending = device_pending,
    .stop = device_stop,
    .mode = device_mode,
    .memory = device_memory,
    .create_2d = device_create_2d,
    .backing = device_backing,
    .destroy = device_destroy,
    .upload = device_upload,
    .scanout = device_scanout,
    .flush = device_flush,
    .context_create = device_context_create,
    .context_destroy = device_context_destroy,
    .context_attach = device_context_attach,
    .create_3d = device_create_3d,
    .transfer = device_transfer,
    .submit = device_submit,
    .allocate = device_allocate,
};

int virtio_display_open(struct display_device *device,
                        aether_handle_t authority,
                        const struct aether_device_info *info) {
    if (info->kind == AETHER_DEVICE_PCI_BAR &&
        !virtio_pci_matches(info, VIRTIO_GPU_DEVICE_ID))
        return AETHER_NOT_FOUND;
    if (info->kind != AETHER_DEVICE_PCI_BAR &&
        info->kind != AETHER_DEVICE_VIRTIO_MMIO)
        return AETHER_NOT_FOUND;
    struct virtio_display *state = ucalloc(1, sizeof(*state));
    if (state == NULL)
        return AETHER_NO_MEMORY;
    int result = info->kind == AETHER_DEVICE_PCI_BAR
                     ? virtio_pci_open(&state->gpu.transport, authority, info)
                     : virtio_mmio_open(&state->gpu.transport, authority, info);
    if (result != AETHER_OK) {
        ufree(state);
        return result == AETHER_NOT_SUPPORTED ? AETHER_NOT_FOUND : result;
    }
    if (state->gpu.transport.device_id != VIRTIO_GPU_DEVICE_ID) {
        virtio_transport_release(&state->gpu.transport);
        ufree(state);
        return AETHER_NOT_FOUND;
    }
    result = virtio_gpu_start(&state->gpu);
    if (result != AETHER_OK) {
        log_failure("starting the GPU", result);
        device_stop(state);
        return result;
    }
    state->info.outputs = state->gpu.scanouts;
    state->info.max_buffer_width = 16384U;
    state->info.max_buffer_height = 16384U;
    state->info.max_stream_bytes =
        VIRTIO_GPU_COMMAND_CAPACITY - sizeof(struct virtio_gpu_cmd_submit);
    build_identity(state, &state->info.identity);
    log_value("scanouts ", state->gpu.scanouts);
    log_value("capset ", state->gpu.capsets);
    state->info.context_init = state->gpu.context_init;
    if (state->gpu.blobs && state->gpu.transport.pci) {
        int status = virtio_pci_shared_region(
            authority, info, VIRTIO_GPU_SHM_ID_HOST_VISIBLE, &state->aperture);
        if (!status) {
            state->info.host_visible = state->aperture.size;
            log_value("host visible bytes ", state->aperture.size);
        } else if (status != AETHER_NOT_FOUND)
            log_failure("opening host visible memory", status);
    }
    result = describe_renderers(state);
    if (result) {
        device_stop(state);
        return result;
    }
    device->ops = &operations;
    device->state = state;
    device->info = state->info;
    return AETHER_OK;
}
