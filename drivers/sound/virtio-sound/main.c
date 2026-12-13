#include "queue.h"
#include <snd.h>
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/device.h>
#include <aether/format.h>
#include <aether/info.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <stdatomic.h>

#define VIRTIO_SND_ID 25U
#define VIRTIO_SND_VERSION_1 (UINT64_C(1) << 32)
#define VIRTIO_SND_FEATURE_EVENT_IDX (UINT64_C(1) << 29)
#define VIRTIO_SND_STATUS_OK UINT32_C(0x8000)
#define VIRTIO_SND_PCM_INFO 0x0100U
#define VIRTIO_SND_PCM_SET_PARAMS 0x0101U
#define VIRTIO_SND_PCM_PREPARE 0x0102U
#define VIRTIO_SND_PCM_RELEASE 0x0103U
#define VIRTIO_SND_PCM_START 0x0104U
#define VIRTIO_SND_PCM_STOP 0x0105U
#define VIRTIO_SND_D_OUTPUT 0U
#define VIRTIO_SND_D_INPUT 1U

struct snd_header {
    uint32_t code;
};
struct snd_query {
    struct snd_header header;
    uint32_t start, count, size;
};
struct snd_pcm_header {
    uint32_t code, stream;
};
struct snd_pcm_device_info {
    uint32_t node, features;
    uint64_t formats, rates;
    uint8_t direction, channels_min, channels_max, padding[5];
};
struct snd_pcm_params {
    struct snd_pcm_header header;
    uint32_t buffer_bytes, period_bytes, features;
    uint8_t channels, format, rate, padding;
};
struct snd_pcm_xfer {
    uint32_t stream;
};
struct snd_pcm_status {
    uint32_t status, latency;
};
struct stream {
    struct aether_snd_pcm_info info;
    struct snd_config configuration;
    enum snd_state state;
    struct client *owner;
    uint64_t completed, queued;
};
struct completion {
    bool done;
    int result;
    void *reply;
    uint32_t length;
};
struct client {
    struct client *next;
    aether_handle_t channel, reply_channel;
    uint64_t tag;
};
struct sound {
    struct virtio_transport transport;
    struct vsnd_queue control, events, transmit, receive;
    struct stream *streams;
    uint32_t stream_count, jack_count, chmap_count, control_count;
    aether_handle_t endpoint_queue, endpoint;
    const struct aether_queue_header *mapping;
    struct client *clients;
    uint64_t next_client_tag;
    bool running;
};

struct playback {
    struct stream *stream;
    size_t bytes;
};

static void playback_completed(void *opaque, int result, const void *bytes,
                               uint32_t length) {
    struct playback *pending = opaque;
    struct stream *stream = pending->stream;
    struct snd_pcm_status status = {0};
    if (result == AETHER_OK && bytes != NULL && length == sizeof(status))
        memcpy(&status, bytes, sizeof(status));
    stream->queued -= pending->bytes;
    if (result == AETHER_OK && status.status == VIRTIO_SND_STATUS_OK)
        stream->completed += pending->bytes;
    else
        stream->state = SND_XRUN;
    ufree(pending);
}

static uint64_t deadline_after(uint64_t interval) {
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    return now < 0 || (uint64_t)now > UINT64_MAX - interval
               ? AETHER_WAIT_FOREVER
               : (uint64_t)now + interval;
}

static bool size_multiply(size_t left, size_t right, size_t *product) {
    if (right != 0 && left > SIZE_MAX / right)
        return false;
    *product = left * right;
    return true;
}

static void completed(void *opaque, int result, const void *reply,
                      uint32_t length) {
    struct completion *completion = opaque;
    if (result == AETHER_OK && length <= completion->length &&
        (length == 0 || reply != NULL)) {
        if (length)
            memcpy(completion->reply, reply, length);
        completion->length = length;
    } else {
        completion->result = result == AETHER_OK ? AETHER_FAULT : result;
    }
    completion->done = true;
}

static int command(struct sound *sound, const void *request,
                   uint32_t request_size, void *reply, uint32_t reply_size,
                   uint32_t minimum, uint32_t *received) {
    struct completion completion = {
        .result = AETHER_OK, .reply = reply, .length = reply_size};
    int result = vsnd_queue_submit(
        &sound->control, request, request_size, reply_size, minimum,
        deadline_after(UINT64_C(5000000000)), completed, &completion);
    if (result != AETHER_OK)
        return result;
    while (!completion.done) {
        result = vsnd_queue_poll(&sound->control);
        if (result != AETHER_OK) {
            (void)virtio_reset(&sound->transport);
            vsnd_queue_cancel(&sound->control, result);
            return result;
        }
        (void)aether_yield();
    }
    if (received)
        *received = completion.length;
    return completion.result;
}

static int negotiate(struct sound *sound, aether_handle_t authority,
                     const struct aether_device_info *info) {
    int result = info->kind == AETHER_DEVICE_PCI_BAR
                     ? virtio_pci_open(&sound->transport, authority, info)
                     : virtio_mmio_open(&sound->transport, authority, info);
    if (result != AETHER_OK)
        return result;
    if (sound->transport.device_id != VIRTIO_SND_ID)
        return AETHER_NOT_FOUND;
    result = virtio_reset(&sound->transport);
    if (result != AETHER_OK)
        return result;
    sound->transport.ops->set_status(
        &sound->transport, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);
    uint64_t features = sound->transport.ops->features(&sound->transport);
    if (!(features & VIRTIO_SND_VERSION_1))
        return AETHER_NOT_SUPPORTED;
    features &= VIRTIO_SND_VERSION_1 | VIRTIO_F_EVENT_IDX;
    sound->transport.ops->set_features(&sound->transport, features);
    sound->transport.ops->set_status(
        &sound->transport, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                               VIRTIO_STATUS_FEATURES_OK);
    if (!(sound->transport.ops->status(&sound->transport) &
          VIRTIO_STATUS_FEATURES_OK))
        return AETHER_NOT_SUPPORTED;
    struct aether_kernel_info kernel;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &kernel, sizeof(kernel)) !=
        sizeof(kernel))
        return AETHER_FAULT;
    if ((result = vsnd_queue_open(&sound->control, &sound->transport, 0)) !=
        AETHER_OK)
        return result;
    if ((result = vsnd_queue_open(&sound->events, &sound->transport, 1)) !=
        AETHER_OK)
        return result;
    if ((result = vsnd_queue_open(&sound->transmit, &sound->transport, 2)) !=
        AETHER_OK)
        return result;
    if ((result = vsnd_queue_open(&sound->receive, &sound->transport, 3)) !=
        AETHER_OK)
        return result;
    sound->transport.ops->set_status(
        &sound->transport, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                               VIRTIO_STATUS_FEATURES_OK |
                               VIRTIO_STATUS_DRIVER_OK);
    uint32_t config[4];
    uint32_t before, after;
    bool stable = false;
    for (size_t attempt = 0; attempt < 32; ++attempt) {
        before = sound->transport.ops->generation(&sound->transport);
        for (size_t index = 0; index < 4; ++index)
            config[index] = sound->transport.ops->config(&sound->transport,
                                                         (uint32_t)(index * 4));
        after = sound->transport.ops->generation(&sound->transport);
        if (before == after) {
            stable = true;
            break;
        }
    }
    if (!stable)
        return AETHER_BUSY;
    sound->jack_count = config[0];
    sound->stream_count = config[1];
    sound->chmap_count = config[2];
    sound->control_count = config[3];
    sound->streams = ucalloc(sound->stream_count, sizeof(*sound->streams));
    if (sound->stream_count && !sound->streams)
        return AETHER_NO_MEMORY;
    if (sound->stream_count) {
        size_t bytes;
        if (!size_multiply(sound->stream_count,
                           sizeof(struct snd_pcm_device_info), &bytes) ||
            bytes > SIZE_MAX - sizeof(uint32_t))
            return AETHER_LIMIT;
        if (bytes > UINT32_MAX - sizeof(uint32_t))
            return AETHER_LIMIT;
        struct snd_query query = {.header = {VIRTIO_SND_PCM_INFO},
                                  .start = 0,
                                  .count = sound->stream_count,
                                  .size = sizeof(struct snd_pcm_device_info)};
        void *reply = umalloc(bytes + sizeof(uint32_t));
        if (!reply)
            return AETHER_NO_MEMORY;
        uint32_t received = 0;
        result = command(sound, &query, sizeof(query), reply,
                         (uint32_t)(bytes + sizeof(uint32_t)), sizeof(uint32_t),
                         &received);
        if (result == AETHER_OK && received >= sizeof(uint32_t)) {
            uint32_t status = *(uint32_t *)reply;
            if (status != VIRTIO_SND_STATUS_OK) {
                result = status == VIRTIO_SND_STATUS_OK + 2
                             ? AETHER_NOT_SUPPORTED
                             : AETHER_FAULT;
            } else if (received != bytes + sizeof(uint32_t)) {
                result = AETHER_FAULT;
            } else {
                struct snd_pcm_device_info *records =
                    (void *)((uint8_t *)reply + sizeof(uint32_t));
                for (uint32_t index = 0; index < sound->stream_count; ++index) {
                    struct snd_pcm_device_info *record = &records[index];
                    sound->streams[index].info = (struct aether_snd_pcm_info){
                        .node = record->node,
                        .features = record->features,
                        .formats = record->formats,
                        .rates = record->rates,
                        .direction = record->direction,
                        .channels_min = record->channels_min,
                        .channels_max = record->channels_max};
                }
            }
        } else if (result == AETHER_OK) {
            result = AETHER_FAULT;
        }
        ufree(reply);
        if (result != AETHER_OK)
            return result;
    }
    return AETHER_OK;
}

static int reply(struct client *client, uint64_t cookie,
                 const struct snd_control *control, aether_handle_t memory,
                 uint64_t offset, uint64_t length) {
    struct aether_message message = {.cookie = cookie,
                                     .memory = memory,
                                     .offset = offset,
                                     .length = length,
                                     .rights = memory ? AETHER_RIGHT_READ |
                                                            AETHER_RIGHT_WRITE |
                                                            AETHER_RIGHT_MAP
                                                      : 0,
                                     .control_length = sizeof(*control)};
    memcpy(message.control, control, sizeof(*control));
    return aether_channel_send(client->reply_channel, &message);
}

static int transfer(struct sound *sound, struct client *client,
                    const struct aether_completion *completion,
                    aether_handle_t memory, const struct snd_control *control) {
    uint32_t index = (uint32_t)control->arguments[0];
    if (index >= sound->stream_count ||
        completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->length == 0 || completion->length > UINT32_MAX - 12U)
        return AETHER_INVALID;
    struct stream *stream = &sound->streams[index];
    bool capture = stream->info.direction == SND_CAPTURE;
    bool enqueue = control->operation == SND_ENQUEUE;
    if ((stream->state != SND_RUNNING &&
         !(enqueue && stream->state == SND_PREPARED)) ||
        (enqueue && capture) || stream->owner != client ||
        (!capture && stream->info.direction != SND_PLAYBACK))
        return AETHER_INVALID;
    size_t bytes = (size_t)completion->length;
    unsigned int frame_bytes = snd_format_bits(stream->configuration.format) *
                               stream->configuration.channels / 8U;
    if (frame_bytes == 0 || bytes % frame_bytes != 0)
        return AETHER_INVALID;
    if (enqueue) {
        if (stream->queued >= stream->configuration.buffer_bytes)
            return AETHER_BUSY;
        size_t available = stream->configuration.buffer_bytes - stream->queued;
        if (bytes > available)
            bytes = available;
    }
    if (bytes > SIZE_MAX - sizeof(struct snd_pcm_xfer))
        return AETHER_LIMIT;
    uint64_t page_offset = completion->offset & ~(AETHER_PAGE_SIZE - 1);
    size_t prefix = (size_t)(completion->offset - page_offset);
    if (bytes > SIZE_MAX - prefix - ((size_t)AETHER_PAGE_SIZE - 1))
        return AETHER_LIMIT;
    size_t mapping_size = (prefix + bytes + (size_t)AETHER_PAGE_SIZE - 1) &
                          ~((size_t)AETHER_PAGE_SIZE - 1);
    int64_t address =
        aether_map_any(0, memory, (size_t)page_offset, mapping_size,
                       capture ? AETHER_PROT_WRITE : AETHER_PROT_READ);
    if (address < 0)
        return (int)address;
    struct snd_pcm_xfer header = {index};
    uint8_t *request = NULL;
    if (!capture) {
        request = umalloc(sizeof(header) + bytes);
        if (!request) {
            (void)aether_unmap(0, (uint64_t)address, mapping_size);
            return AETHER_NO_MEMORY;
        }
        memcpy(request, &header, sizeof(header));
        memcpy(request + sizeof(header),
               (const void *)(uintptr_t)((uintptr_t)address + prefix), bytes);
    }
    uint8_t *pcm = (uint8_t *)(uintptr_t)((uintptr_t)address + prefix);
    struct snd_pcm_status status = {0};
    uint8_t *capture_reply =
        capture ? ucalloc(1, bytes + sizeof(status)) : NULL;
    if (capture && capture_reply == NULL) {
        (void)aether_unmap(0, (uint64_t)address, mapping_size);
        return AETHER_NO_MEMORY;
    }
    if (enqueue) {
        struct playback *pending = ucalloc(1, sizeof(*pending));
        int result = AETHER_NO_MEMORY;
        if (pending != NULL) {
            pending->stream = stream;
            pending->bytes = bytes;
            result = vsnd_queue_submit(
                &sound->transmit, request, (uint32_t)(sizeof(header) + bytes),
                sizeof(status), sizeof(status), AETHER_WAIT_FOREVER,
                playback_completed, pending);
            if (result == AETHER_OK)
                stream->queued += bytes;
            else
                ufree(pending);
        }
        ufree(request);
        (void)aether_unmap(0, (uint64_t)address, mapping_size);
        struct snd_control response = {
            .version = SND_VERSION, .operation = SND_ENQUEUE, .status = result};
        response.arguments[0] = result == AETHER_OK ? bytes : 0;
        return reply(client, completion->cookie, &response, 0, 0, 0);
    }
    struct completion done = {
        .result = AETHER_OK,
        .reply = capture ? (void *)capture_reply : (void *)&status,
        .length =
            capture ? (uint32_t)(bytes + sizeof(status)) : sizeof(status)};
    struct vsnd_queue *queue = capture ? &sound->receive : &sound->transmit;
    int result = vsnd_queue_submit(
        queue, capture ? (const void *)&header : (const void *)request,
        capture ? sizeof(header) : (uint32_t)(sizeof(header) + bytes),
        capture ? (uint32_t)(bytes + sizeof(status)) : sizeof(status),
        capture ? 0 : sizeof(status), deadline_after(UINT64_C(5000000000)),
        completed, &done);
    if (request)
        ufree(request);
    if (!capture || result != AETHER_OK)
        (void)aether_unmap(0, (uint64_t)address, mapping_size);
    while (result == AETHER_OK && !done.done) {
        result = vsnd_queue_poll(queue);
        if (result == AETHER_OK)
            (void)aether_yield();
    }
    if (result != AETHER_OK) {
        (void)virtio_reset(&sound->transport);
        vsnd_queue_cancel(queue, result);
    }
    if (capture && done.done) {
        if (result == AETHER_OK && done.result == AETHER_OK &&
            done.length >= sizeof(status)) {
            size_t received_pcm = done.length - sizeof(status);
            if (received_pcm > bytes)
                received_pcm = bytes;
            memcpy(pcm, capture_reply, received_pcm);
            memcpy(&status, capture_reply + received_pcm, sizeof(status));
        }
        (void)aether_unmap(0, (uint64_t)address, mapping_size);
    }
    struct snd_control response = {.version = SND_VERSION,
                                   .operation = SND_TRANSFER,
                                   .status = result == AETHER_OK ? done.result
                                                                 : result};
    if (result == AETHER_OK && done.result == AETHER_OK) {
        if (status.status != VIRTIO_SND_STATUS_OK)
            response.status = AETHER_FAULT;
        response.arguments[0] = capture ? done.length - sizeof(status) : bytes;
        response.arguments[1] = capture ? 0 : status.latency;
        if (response.status == AETHER_OK)
            stream->completed += response.arguments[0];
    } else {
        stream->state = SND_XRUN;
    }
    if (capture_reply)
        ufree(capture_reply);
    return reply(client, completion->cookie, &response, 0, 0, 0);
}

static int pcm_control(struct sound *sound, uint32_t operation, uint32_t index,
                       const struct snd_config *configuration) {
    struct snd_pcm_header header = {.code = operation, .stream = index};
    const void *request = &header;
    uint32_t request_size = sizeof(header);
    struct snd_pcm_params params;
    if (operation == VIRTIO_SND_PCM_SET_PARAMS) {
        uint32_t rate = 0;
        for (size_t i = 0; i < sizeof(snd_rates) / sizeof(snd_rates[0]); ++i)
            if (snd_rates[i] == configuration->rate)
                rate = (uint32_t)i;
        params = (struct snd_pcm_params){
            .header = header,
            .buffer_bytes = configuration->buffer_bytes,
            .period_bytes = configuration->period_bytes,
            .channels = (uint8_t)configuration->channels,
            .format = (uint8_t)configuration->format,
            .rate = (uint8_t)rate};
        request = &params;
        request_size = sizeof(params);
    }
    uint32_t status = 0;
    uint32_t received = 0;
    int result = command(sound, request, request_size, &status, sizeof(status),
                         sizeof(status), &received);
    if (result == AETHER_OK &&
        (received != sizeof(status) || status != VIRTIO_SND_STATUS_OK))
        result = status == VIRTIO_SND_STATUS_OK + 2 ? AETHER_NOT_SUPPORTED
                                                    : AETHER_FAULT;
    return result;
}

/* RELEASE returns every buffer before replying, including a prepared stream's
 * prefill. Collect completions before resetting positions or changing owners.
 */
static int pcm_release(struct sound *sound, uint32_t index) {
    struct stream *stream = &sound->streams[index];
    int result = AETHER_OK;
    if (stream->state == SND_OPEN)
        return result;
    if (stream->state == SND_RUNNING || stream->state == SND_XRUN)
        result = pcm_control(sound, VIRTIO_SND_PCM_STOP, index, NULL);
    if (result == AETHER_OK)
        result = pcm_control(sound, VIRTIO_SND_PCM_RELEASE, index, NULL);
    uint64_t deadline = deadline_after(UINT64_C(5000000000));
    while (result == AETHER_OK && stream->queued != 0) {
        result = vsnd_queue_poll(&sound->transmit);
        if (result == AETHER_OK && stream->queued != 0) {
            if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
                result = AETHER_TIMED_OUT;
            else
                (void)aether_yield();
        }
    }
    if (result == AETHER_OK) {
        stream->state = SND_OPEN;
        stream->completed = 0;
    }
    return result;
}

static int serve_request(struct sound *sound, struct client *client,
                         const struct aether_completion *completion,
                         aether_handle_t capability) {
    struct snd_control request;
    int result = snd_decode(completion, &request);
    if (result != AETHER_OK) {
        if (capability)
            (void)aether_destroy_handle(capability);
        return result;
    }
    if (request.operation == SND_TRANSFER || request.operation == SND_ENQUEUE) {
        result = transfer(sound, client, completion, capability, &request);
        if (capability)
            (void)aether_destroy_handle(capability);
        if (result != AETHER_OK) {
            struct snd_control response = {.version = SND_VERSION,
                                           .operation = request.operation,
                                           .status = result};
            return reply(client, completion->cookie, &response, 0, 0, 0);
        }
        return result;
    }
    struct snd_control response = {.version = SND_VERSION,
                                   .operation = request.operation,
                                   .status = AETHER_OK};
    aether_handle_t output = 0;
    uint64_t output_length = 0;
    uint32_t index = (uint32_t)request.arguments[0];
    switch (request.operation) {
    case SND_CARD_INFO:
        response.arguments[0] = sound->stream_count;
        response.arguments[1] = sound->jack_count;
        response.arguments[2] = sound->chmap_count;
        break;
    case SND_PCM_INFO:
        if (index >= sound->stream_count) {
            result = AETHER_NOT_FOUND;
            break;
        }
        output_length = sizeof(struct aether_snd_pcm_info);
        {
            int64_t made = aether_memory_create(
                (size_t)output_length, AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (made < 0) {
                result = (int)made;
                break;
            }
            output = (aether_handle_t)made;
            int64_t mapped =
                aether_map_any(0, output, 0, (size_t)AETHER_PAGE_SIZE,
                               AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (mapped < 0) {
                result = (int)mapped;
                break;
            }
            memcpy((void *)(uintptr_t)mapped, &sound->streams[index].info,
                   sizeof(struct aether_snd_pcm_info));
            (void)aether_unmap(0, (uint64_t)mapped, (size_t)AETHER_PAGE_SIZE);
        }
        break;
    case SND_CONFIGURE: {
        struct snd_config config;
        memcpy(&config, request.arguments, sizeof(config));
        index = config.stream;
        if (index >= sound->stream_count)
            result = AETHER_INVALID;
        else if (sound->streams[index].owner &&
                 sound->streams[index].owner != client)
            result = AETHER_BUSY;
        else if ((result = snd_config_validate(&sound->streams[index].info,
                                               &config)) == AETHER_OK) {
            struct stream *stream = &sound->streams[index];
            if (stream->owner == client)
                result = pcm_release(sound, index);
            if (result == AETHER_OK)
                result = pcm_control(sound, VIRTIO_SND_PCM_SET_PARAMS, index,
                                     &config);
            if (result == AETHER_OK) {
                stream->owner = client;
                stream->configuration = config;
                stream->state = SND_SETUP;
            }
        }
        break;
    }
    case SND_PREPARE:
        if (index >= sound->stream_count ||
            sound->streams[index].owner != client)
            result = AETHER_INVALID;
        else {
            struct stream *stream = &sound->streams[index];
            if (stream->state != SND_SETUP) {
                result = pcm_release(sound, index);
                if (result == AETHER_OK)
                    result = pcm_control(sound, VIRTIO_SND_PCM_SET_PARAMS,
                                         index, &stream->configuration);
            }
            if (result == AETHER_OK)
                result =
                    pcm_control(sound, VIRTIO_SND_PCM_PREPARE, index, NULL);
            if (result == AETHER_OK) {
                sound->streams[index].state = SND_PREPARED;
                sound->streams[index].completed = 0;
            }
        }
        break;
    case SND_START:
    case SND_STOP:
    case SND_RELEASE:
        if (index >= sound->stream_count ||
            sound->streams[index].owner != client) {
            result = AETHER_INVALID;
        } else {
            struct stream *stream = &sound->streams[index];
            if (request.operation == SND_START)
                result =
                    stream->state == SND_PREPARED
                        ? pcm_control(sound, VIRTIO_SND_PCM_START, index, NULL)
                        : AETHER_INVALID;
            else
                result = pcm_release(sound, index);
            if (result == AETHER_OK && request.operation == SND_STOP)
                result = pcm_control(sound, VIRTIO_SND_PCM_SET_PARAMS, index,
                                     &stream->configuration);
            if (result == AETHER_OK) {
                sound->streams[index].state =
                    request.operation == SND_START  ? SND_RUNNING
                    : request.operation == SND_STOP ? SND_SETUP
                                                    : SND_OPEN;
                if (request.operation == SND_RELEASE)
                    sound->streams[index].owner = NULL;
            }
        }
        break;
    case SND_STATUS:
        if (index >= sound->stream_count)
            result = AETHER_NOT_FOUND;
        else {
            response.arguments[0] = sound->streams[index].state;
            struct stream *stream = &sound->streams[index];
            response.arguments[1] = stream->completed;
            uint64_t frame_bytes =
                snd_format_bits(stream->configuration.format) *
                stream->configuration.channels / 8U;
            response.arguments[2] =
                frame_bytes && stream->configuration.rate
                    ? stream->queued * UINT64_C(1000000000) /
                          (frame_bytes * stream->configuration.rate)
                    : 0;
        }
        break;
    case SND_CLOSE:
        response.status = reply(client, completion->cookie, &response, 0, 0, 0);
        return response.status;
    default:
        result = AETHER_NOT_SUPPORTED;
        break;
    }
    if (capability)
        (void)aether_destroy_handle(capability);
    response.status = result;
    int sent =
        reply(client, completion->cookie, &response, output, 0, output_length);
    if (output)
        (void)aether_destroy_handle(output);
    return sent;
}

static void disconnect_client(struct sound *sound, uint64_t tag) {
    struct client **link = &sound->clients;
    while (*link && (*link)->tag != tag)
        link = &(*link)->next;
    if (!*link)
        return;
    struct client *client = *link;
    *link = client->next;
    for (uint32_t index = 0; index < sound->stream_count; ++index) {
        struct stream *stream = &sound->streams[index];
        if (stream->owner != client)
            continue;
        (void)pcm_release(sound, index);
        stream->state = SND_OPEN;
        stream->owner = NULL;
    }
    (void)aether_channel_close(client->channel);
    (void)aether_destroy_handle(client->channel);
    (void)aether_destroy_handle(client->reply_channel);
    ufree(client);
}

static uint64_t allocate_client_tag(struct sound *sound) {
    for (;;) {
        if (++sound->next_client_tag == 0)
            continue;
        bool used = false;
        for (struct client *current = sound->clients; current != NULL;
             current = current->next)
            if (current->tag == sound->next_client_tag) {
                used = true;
                break;
            }
        if (!used)
            return sound->next_client_tag;
    }
}

static int connect_client(struct sound *sound,
                          const struct aether_completion *completion,
                          aether_handle_t reply_channel) {
    struct client *client = ucalloc(1, sizeof(*client));
    if (!client) {
        (void)aether_destroy_handle(reply_channel);
        return AETHER_NO_MEMORY;
    }
    client->tag = allocate_client_tag(sound);
    client->reply_channel = reply_channel;
    int64_t channel =
        aether_channel_create_tagged(sound->endpoint_queue, client->tag);
    if (channel < 0) {
        (void)aether_destroy_handle(reply_channel);
        ufree(client);
        return (int)channel;
    }
    client->channel = (aether_handle_t)channel;
    client->next = sound->clients;
    sound->clients = client;
    struct snd_control response = {
        .version = SND_VERSION, .operation = SND_CONNECT, .status = AETHER_OK};
    struct aether_message message = {.capability = client->channel,
                                     .rights = AETHER_RIGHT_WRITE |
                                               AETHER_RIGHT_DUPLICATE |
                                               AETHER_RIGHT_TRANSFER,
                                     .cookie = completion->cookie,
                                     .control_length = sizeof(response)};
    memcpy(message.control, &response, sizeof(response));
    int result = aether_channel_send(reply_channel, &message);
    if (result != AETHER_OK) {
        sound->clients = client->next;
        (void)aether_channel_close(client->channel);
        (void)aether_destroy_handle(client->channel);
        (void)aether_destroy_handle(client->reply_channel);
        ufree(client);
    }
    return result;
}

static int scan_device(struct sound *sound,
                       const struct aether_bootstrap *boot) {
    struct aether_device_info info;
    for (uint64_t offset = 0;; offset += sizeof(info)) {
        int64_t bytes = aether_get_kernel_info(AETHER_INFO_DEVICES, offset,
                                               &info, sizeof(info));
        if (bytes == 0) {
            return AETHER_NOT_FOUND;
        }
        if (bytes != sizeof(info))
            return AETHER_FAULT;
        if (info.kind == AETHER_DEVICE_PCI_BAR && info.pci_vendor == 0x1af4U &&
            info.pci_device >= 0x1040U && info.pci_device <= 0x107fU &&
            info.pci_device - 0x1040U == VIRTIO_SND_ID) {
            int result = negotiate(sound, boot->devices, &info);
            if (result == AETHER_OK)
                return result;
            virtio_transport_close(&sound->transport);
            if (result != AETHER_NOT_FOUND && result != AETHER_NOT_SUPPORTED)
                return result;
        }
    }
}

int aether_main(const struct aether_bootstrap *boot) {
    if (!boot || boot->version != AETHER_BOOT_VERSION ||
        boot->size < sizeof(*boot) || !boot->devices || !boot->endpoint)
        return AETHER_INVALID;
    struct sound *sound = ucalloc(1, sizeof(*sound));
    if (!sound)
        return AETHER_NO_MEMORY;
    int result = scan_device(sound, boot);
    if (result != AETHER_OK) {
        ufree(sound);
        return result == AETHER_NOT_FOUND ? AETHER_OK : result;
    }
    int64_t queue = aether_queue_create(AETHER_QUEUE_MAX_CAPACITY);
    if (queue < 0) {
        result = (int)queue;
        goto done;
    }
    sound->endpoint_queue = (aether_handle_t)queue;
    int64_t mapping = aether_queue_map(sound->endpoint_queue, 0, 0);
    if (mapping < 0) {
        result = (int)mapping;
        goto done;
    }
    sound->mapping = (const void *)(uintptr_t)mapping;
    int64_t endpoint = aether_channel_create(sound->endpoint_queue);
    if (endpoint < 0) {
        result = (int)endpoint;
        goto done;
    }
    sound->endpoint = (aether_handle_t)endpoint;
    result = ambus_register(boot->endpoint, sound->endpoint, "sound/0", 1);
    if (result != AETHER_OK)
        goto done;
    sound->running = true;
    while (sound->running) {
        result = vsnd_queue_poll(&sound->transmit);
        if (result != AETHER_OK) {
            (void)virtio_reset(&sound->transport);
            vsnd_queue_cancel(&sound->transmit, result);
            break;
        }
        struct aether_completion completion;
        aether_handle_t capability = 0;
        result = aether_queue_receive(sound->endpoint_queue, sound->mapping,
                                      &completion, &capability);
        if (result == AETHER_OK &&
            completion.flags == AETHER_COMPLETION_CHANNEL &&
            completion.control_length == 0) {
            disconnect_client(sound, completion.tag);
        } else if (result == AETHER_OK &&
                   completion.control_length == sizeof(struct snd_control)) {
            struct snd_control request;
            if (snd_decode(&completion, &request) == AETHER_OK &&
                request.operation == SND_CONNECT && capability)
                (void)connect_client(sound, &completion, capability);
            else {
                struct client *client = sound->clients;
                while (client && client->tag != completion.tag)
                    client = client->next;
                if (client)
                    (void)serve_request(sound, client, &completion, capability);
                else if (capability)
                    (void)aether_destroy_handle(capability);
            }
        } else if (capability) {
            (void)aether_destroy_handle(capability);
        }
        if (result == AETHER_BUSY)
            (void)aether_queue_wait(sound->endpoint_queue, sound->mapping,
                                    deadline_after(sound->transmit.pending
                                                       ? UINT64_C(1000000)
                                                       : UINT64_C(10000000)));
    }
done:
    (void)virtio_reset(&sound->transport);
    vsnd_queue_cancel(&sound->transmit, AETHER_CLOSED);
    while (sound->clients) {
        struct client *client = sound->clients;
        sound->clients = client->next;
        (void)aether_destroy_handle(client->channel);
        (void)aether_destroy_handle(client->reply_channel);
        ufree(client);
    }
    vsnd_queue_close(&sound->receive);
    vsnd_queue_close(&sound->transmit);
    vsnd_queue_close(&sound->events);
    vsnd_queue_close(&sound->control);
    ufree(sound->streams);
    virtio_transport_close(&sound->transport);
    if (sound->endpoint)
        (void)aether_destroy_handle(sound->endpoint);
    if (sound->mapping)
        (void)aether_unmap(0, (uintptr_t)sound->mapping,
                           sound->mapping->mapping_size);
    if (sound->endpoint_queue)
        (void)aether_destroy_handle(sound->endpoint_queue);
    ufree(sound);
    return result;
}
