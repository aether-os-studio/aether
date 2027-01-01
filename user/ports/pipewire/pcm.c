#include "config.h"
#include "pcm.h"
#include <aether/boot.h>
#include <aether/device-server.h>
#include <aether/syscall.h>
#include <pipewire/impl.h>
#include <port-ipc.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/dynamic.h>
#include <unistd.h>

struct pcm_service {
    struct device_server server;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_loop *loop;
    struct spa_source *watch, *reap;
    uint32_t rate, channels, frames, periods;
};

struct pcm_stream {
    struct device_peer *peer;
    struct pw_stream *stream;
    struct spa_hook listener;
    size_t stride;
    bool capture;
    uint64_t transferred, lost;
};

static void transfer(struct pcm_stream *s, uint8_t *data, size_t size) {
    struct device_lane *lane = device_lane_find(s->peer->lanes, 0);
    size_t available = 0;
    int status = device_available(lane, &available);
    if (status == AETHER_CLOSED) {
        struct pcm_service *service = s->peer->service;
        pw_loop_signal_event(service->loop, service->reap);
    }
    size_t usable = SPA_MIN(size, available);
    usable -= usable % s->stride;
    size_t done = 0;
    while (done < usable) {
        void *span;
        size_t n;
        if (device_span(lane, &span, &n))
            break;
        n = SPA_MIN(n, usable - done);
        if (s->capture)
            memcpy(span, data + done, n);
        else
            memcpy(data + done, span, n);
        if (device_advance(lane, n))
            break;
        done += n;
    }
    if (!s->capture && done < size)
        memset(data + done, 0, size - done);
    s->transferred += done / s->stride;
    s->lost += (size - done) / s->stride;
}

static void process(void *data) {
    struct pcm_stream *s = data;
    struct pw_buffer *buf = pw_stream_dequeue_buffer(s->stream);
    if (!buf)
        return;
    struct spa_data *d = buf->buffer->datas;
    if (buf->buffer->n_datas && d->data && d->chunk) {
        if (s->capture) {
            size_t offset = SPA_MIN(d->chunk->offset, d->maxsize);
            size_t size = SPA_MIN(d->chunk->size, d->maxsize - offset);
            transfer(s, (uint8_t *)d->data + offset, size - size % s->stride);
        } else {
            size_t frames = d->maxsize / s->stride;
            if (buf->requested && buf->requested < frames)
                frames = buf->requested;
            transfer(s, d->data, frames * s->stride);
            d->chunk->offset = 0;
            d->chunk->stride = s->stride;
            d->chunk->size = frames * s->stride;
            buf->size = frames;
        }
    }
    pw_stream_queue_buffer(s->stream, buf);
}

static const struct pw_stream_events events = {
    .version = PW_VERSION_STREAM_EVENTS, .process = process};

static void disconnect_pcm(struct device_peer *peer) {
    struct pcm_stream *s = peer->context;
    if (!s)
        return;
    spa_hook_remove(&s->listener);
    pw_stream_destroy(s->stream);
    free(s);
    peer->context = NULL;
}

static int attach_pcm(struct device_peer *peer, uint32_t key,
                      enum device_direction direction, size_t capacity) {
    if (peer->context || key || !capacity ||
        (direction != DEVICE_TO_DRIVER && direction != DEVICE_FROM_DRIVER))
        return AETHER_INVALID;
    return AETHER_OK;
}

static int directions(void *data, struct pw_global *global) {
    if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Node))
        return 0;
    const struct pw_properties *props =
        pw_impl_node_get_properties(pw_global_get_object(global));
    const char *role = pw_properties_get(props, PW_KEY_MEDIA_CLASS);
    if (spa_streq(role, "Audio/Sink"))
        *(unsigned *)data |= PW_PCM_OUTPUT;
    if (spa_streq(role, "Audio/Source"))
        *(unsigned *)data |= PW_PCM_INPUT;
    return 0;
}

static int control_pcm(struct device_peer *peer, struct device_rpc *rpc,
                       const struct device_cap *offer,
                       struct device_cap *result) {
    struct pcm_service *b = peer->service;
    struct pcm_stream *s = peer->context;
    if (rpc->method == PW_PCM_STATUS && s) {
        const char *error = NULL;
        if (pw_stream_get_state(s->stream, &error) == PW_STREAM_STATE_ERROR)
            return AETHER_CLOSED;
        rpc->arg[0] = s->transferred;
        rpc->arg[1] = s->lost;
        return AETHER_OK;
    }
    unsigned devices = 0;
    pw_context_for_each_global(b->context, directions, &devices);
    if (rpc->method == PW_PCM_INFO) {
        rpc->arg[0] = b->rate;
        rpc->arg[1] = b->channels;
        rpc->arg[2] = b->frames;
        rpc->arg[3] = b->periods;
        rpc->arg[4] = devices;
        return AETHER_OK;
    }
    if (rpc->method != PW_PCM_CONFIGURE)
        return AETHER_NOT_SUPPORTED;
    struct device_lane *lane = device_lane_find(peer->lanes, 0);
    if (s || !lane || !rpc->arg[0] || rpc->arg[0] > UINT32_MAX ||
        !rpc->arg[1] || rpc->arg[1] > SPA_AUDIO_MAX_CHANNELS ||
        (rpc->arg[2] != PW_PCM_S16 && rpc->arg[2] != PW_PCM_F32))
        return AETHER_INVALID;
    if (!(devices & (lane->producer ? PW_PCM_INPUT : PW_PCM_OUTPUT)))
        return AETHER_NOT_FOUND;

    struct spa_audio_info_raw format = {.format = rpc->arg[2] == PW_PCM_S16
                                                      ? SPA_AUDIO_FORMAT_S16_LE
                                                      : SPA_AUDIO_FORMAT_F32_LE,
                                        .rate = rpc->arg[0],
                                        .channels = rpc->arg[1]};
    if (format.channels == 1)
        format.position[0] = SPA_AUDIO_CHANNEL_MONO;
    else if (format.channels == 2) {
        format.position[0] = SPA_AUDIO_CHANNEL_FL;
        format.position[1] = SPA_AUDIO_CHANNEL_FR;
    } else
        format.flags = SPA_AUDIO_FLAG_UNPOSITIONED;
    size_t stride = format.channels * (rpc->arg[2] == PW_PCM_S16 ? 2 : 4);
    if (stride > lane->capacity)
        return AETHER_INVALID;
    s = calloc(1, sizeof(*s));
    if (!s)
        return AETHER_NO_MEMORY;
    s->peer = peer;
    s->capture = lane->producer;
    s->stride = stride;
    struct pw_properties *props =
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY,
                          s->capture ? "Capture" : "Playback",
                          PW_KEY_MEDIA_ROLE, "Multimedia", NULL);
    if (!props) {
        free(s);
        return AETHER_NO_MEMORY;
    }
    pw_properties_setf(props, PW_KEY_NODE_NAME,
                       "aether.pcm.%" PRIu64 ".%" PRIu64, peer->program,
                       peer->tag);
    s->stream = pw_stream_new(
        b->core, pw_properties_get(props, PW_KEY_NODE_NAME), props);
    if (!s->stream) {
        free(s);
        return AETHER_NO_MEMORY;
    }
    peer->context = s;
    pw_stream_add_listener(s->stream, &s->listener, &events, s);
    struct spa_pod_dynamic_builder builder;
    spa_pod_dynamic_builder_init(&builder, NULL, 0, sizeof(format));
    const struct spa_pod *param =
        spa_format_audio_raw_build(&builder.b, SPA_PARAM_EnumFormat, &format);
    int res = param
                  ? pw_stream_connect(
                        s->stream,
                        s->capture ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT,
                        PW_ID_ANY,
                        PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_AUTOCONNECT,
                        &param, 1)
                  : -ENOMEM;
    spa_pod_dynamic_builder_clean(&builder);
    if (res < 0) {
        disconnect_pcm(peer);
        return AETHER_NOT_SUPPORTED;
    }
    return AETHER_OK;
}

static const struct device_ops ops = {.protocol = PW_PCM_VERSION,
                                      .disconnect = disconnect_pcm,
                                      .attach = attach_pcm,
                                      .control = control_pcm};

static void collect(void *data, uint64_t count) {
    struct pcm_service *b = data;
    int status = device_server_poll(&b->server);
    if (status)
        pw_log_warn("PCM control queue failed: %d", status);
}

static void dispatch(void *data, int fd, uint32_t mask) { collect(data, 0); }

void pcm_service_close(struct pcm_service *b) {
    if (!b)
        return;
    if (b->watch)
        pw_loop_destroy_source(b->loop, b->watch);
    device_server_close(&b->server);
    if (b->reap)
        pw_loop_destroy_source(b->loop, b->reap);
    free(b);
}

struct pcm_service *pcm_service_open(struct pw_context *context,
                                     struct pw_core *core, uint32_t rate,
                                     uint32_t channels, uint32_t frames,
                                     uint32_t periods) {
    struct pcm_service *b = calloc(1, sizeof(*b));
    if (!b)
        return NULL;
    b->context = context;
    b->core = core;
    b->loop = pw_context_get_main_loop(context);
    b->rate = rate;
    b->channels = channels;
    b->frames = frames;
    b->periods = periods;
    if (device_server_open(&b->server, aether_entry_bootstrap()->endpoint,
                           PW_PCM_SERVICE, &ops)) {
        free(b);
        return NULL;
    }
    b->server.context = b;
    b->reap = pw_loop_add_event(b->loop, collect, b);
    if (!b->reap)
        goto fail;
    struct device_port *port = &b->server.port;
    int fd = port_queue_open(port->queue, port->mapping);
    if (fd < 0)
        goto fail;
    b->watch = pw_loop_add_io(b->loop, fd, SPA_IO_IN, true, dispatch, b);
    if (!b->watch) {
        close(fd);
        goto fail;
    }
    return b;
fail:
    pcm_service_close(b);
    return NULL;
}
