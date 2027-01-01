#include "config.h"
#include <aether/boot.h>
#include <aether/monitor.h>
#include <aether/syscall.h>
#include <pipewire/impl.h>
#include <port-ipc.h>
#include <snd.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/dynamic.h>
#include <unistd.h>

struct pcm_service *pcm_service_open(struct pw_context *, struct pw_core *,
                                     uint32_t, uint32_t, uint32_t, uint32_t);
void pcm_service_close(struct pcm_service *);

struct backend {
    struct pcm_service *pcm;
    struct pw_context *context;
    struct pw_loop *loop;
    struct pw_core *core;
    struct spa_hook module_listener, context_listener;
    struct ambus_monitor cards;
    struct spa_source *watch, *routes;
    uint32_t rate, frames, periods, channels;
};

struct period {
    uint64_t cookie;
    uint32_t offset, size, used;
};

struct pcm {
    struct pcm *next;
    struct backend *backend;
    aether_handle_t endpoint;
    struct snd_client client;
    struct snd_config config;
    uint32_t stride;
    bool capture;
    struct pw_stream *stream;
    struct spa_hook listener;
    struct spa_source *replies;
    aether_handle_t memory;
    uint8_t *samples;
    struct period *periods;
    uint32_t head, tail, queued, unsent;
};

static const struct {
    enum snd_format snd;
    enum spa_audio_format spa;
} formats[] = {
    {SND_FLOAT, SPA_AUDIO_FORMAT_F32_LE},
    {SND_S32, SPA_AUDIO_FORMAT_S32_LE},
    {SND_S24_32, SPA_AUDIO_FORMAT_S24_32_LE},
    {SND_S24_3, SPA_AUDIO_FORMAT_S24_LE},
    {SND_S16, SPA_AUDIO_FORMAT_S16_LE},
    {SND_FLOAT64, SPA_AUDIO_FORMAT_F64_LE},
    {SND_U32, SPA_AUDIO_FORMAT_U32_LE},
    {SND_U24_32, SPA_AUDIO_FORMAT_U24_32_LE},
    {SND_U24_3, SPA_AUDIO_FORMAT_U24_LE},
    {SND_U16, SPA_AUDIO_FORMAT_U16_LE},
    {SND_S20_3, SPA_AUDIO_FORMAT_S20_LE},
    {SND_S18_3, SPA_AUDIO_FORMAT_S18_LE},
    {SND_S8, SPA_AUDIO_FORMAT_S8},
    {SND_U8, SPA_AUDIO_FORMAT_U8},
    {SND_A_LAW, SPA_AUDIO_FORMAT_ALAW},
    {SND_MU_LAW, SPA_AUDIO_FORMAT_ULAW},
};

static int choose_format(struct pcm *p, const struct aether_snd_pcm_info *caps,
                         struct spa_audio_info_raw *format) {
    struct backend *b = p->backend;
    struct snd_config *c = &p->config;
    for (size_t i = 0; i < SPA_N_ELEMENTS(formats); i++) {
        if (caps->formats & (UINT64_C(1) << formats[i].snd)) {
            c->format = formats[i].snd;
            format->format = formats[i].spa;
            break;
        }
    }
    uint32_t distance = UINT32_MAX;
    for (size_t i = 0; i < SPA_N_ELEMENTS(snd_rates); i++) {
        uint32_t rate = snd_rates[i];
        uint32_t diff = rate < b->rate ? b->rate - rate : rate - b->rate;
        if ((caps->rates & (UINT64_C(1) << i)) && diff < distance) {
            distance = diff;
            c->rate = rate;
        }
    }
    c->channels =
        SPA_CLAMP(b->channels, caps->channels_min, caps->channels_max);
    if (!format->format || !c->channels || !c->rate ||
        c->channels > SPA_N_ELEMENTS(format->position))
        return -ENOTSUP;
    p->stride = c->channels * snd_format_bits(c->format) / 8;
    if (b->frames > UINT32_MAX / p->stride ||
        b->periods > UINT32_MAX / (b->frames * p->stride))
        return -EOVERFLOW;
    c->period_bytes = b->frames * p->stride;
    c->buffer_bytes = c->period_bytes * b->periods;
    format->rate = c->rate;
    format->channels = c->channels;
    static const uint32_t layout[] = {
        SPA_AUDIO_CHANNEL_FL,  SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC,
        SPA_AUDIO_CHANNEL_LFE, SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR,
        SPA_AUDIO_CHANNEL_SL,  SPA_AUDIO_CHANNEL_SR};
    for (uint32_t i = 0; i < c->channels; i++)
        format->position[i] = c->channels == 1 ? SPA_AUDIO_CHANNEL_MONO
                              : i < SPA_N_ELEMENTS(layout)
                                  ? layout[i]
                                  : SPA_AUDIO_CHANNEL_START_Aux + i;
    return snd_config_validate(caps, c) ? -EINVAL : 0;
}

/* The PipeWire main loop owns both the stream callbacks and the driver
 * completion queue. No driver round trip is needed on the graph thread. */
static void stop(struct pcm *p) {
    if (p->replies) {
        pw_loop_destroy_source(p->backend->loop, p->replies);
        p->replies = NULL;
    }
    if (p->client.session) {
        uint64_t args[SND_SLOTS] = {p->config.stream};
        snd_client_send(&p->client, SND_RELEASE, args, 0, 0, 0, 0, NULL);
    }
    snd_client_close(&p->client);
    if (p->samples)
        aether_unmap(
            0, (uintptr_t)p->samples,
            SPA_ROUND_UP_N((size_t)p->config.buffer_bytes, AETHER_PAGE_SIZE));
    if (p->memory)
        aether_destroy_handle(p->memory);
    p->samples = NULL;
    p->memory = 0;
    p->head = p->tail = p->queued = p->unsent = 0;
    free(p->periods);
    p->periods = NULL;
}

/* A busy channel has accepted no message. Retain the outstanding periods
 * in their ring slots and retry in order on the next graph or driver event. */
static int flush_periods(struct pcm *p) {
    uint64_t args[SND_SLOTS] = {p->config.stream};
    uint32_t rights = AETHER_RIGHT_MAP | AETHER_RIGHT_READ |
                      (p->capture ? AETHER_RIGHT_WRITE : 0);
    while (p->unsent) {
        uint32_t index =
            (p->tail + p->backend->periods - p->unsent) % p->backend->periods;
        struct period *slot = &p->periods[index];
        int status =
            snd_client_send(&p->client, SND_TRANSFER, args, p->memory, rights,
                            slot->offset, slot->size, &slot->cookie);
        if (status == AETHER_BUSY)
            break;
        if (status)
            return -EIO;
        --p->unsent;
    }
    return 0;
}

static void submit(struct pcm *p, const uint8_t *src, size_t size) {
    struct period *slot = &p->periods[p->tail];
    if (src)
        memcpy(p->samples + slot->offset, src, size);
    slot->size = (uint32_t)size;
    slot->used = 0;
    slot->cookie = 0;
    p->tail = (p->tail + 1) % p->backend->periods;
    p->queued++;
    p->unsent++;
}

static void completed(void *data, int fd, uint32_t mask) {
    struct pcm *p = data;
    for (;;) {
        struct snd_control reply;
        uint64_t cookie;
        int status = snd_client_receive(&p->client, &reply, &cookie, 0);
        if (status == AETHER_BUSY) {
            if (flush_periods(p))
                break;
            return;
        }
        if (status || reply.operation != SND_TRANSFER || reply.status) {
            pw_log_warn("completion PCM %u: %d", p->config.stream,
                        status ? status : reply.status);
            break;
        }
        struct period *slot = NULL;
        for (size_t i = 0; i < p->backend->periods; i++)
            if (p->periods[i].cookie == cookie) {
                slot = &p->periods[i];
                break;
            }
        if (!slot || reply.arguments[0] > slot->size ||
            reply.arguments[0] % p->stride)
            break;
        slot->cookie = 0;
        slot->size = (uint32_t)reply.arguments[0];
        while (!p->capture && p->queued > p->unsent &&
               !p->periods[p->head].cookie) {
            p->head = (p->head + 1) % p->backend->periods;
            p->queued--;
        }
    }
    pw_stream_set_error(p->stream, -EIO, "Aether PCM transfer failed");
}

static int start(struct pcm *p) {
    uint32_t prot = AETHER_PROT_READ | AETHER_PROT_WRITE;
    struct snd_control reply;
    uint64_t args[SND_SLOTS] = {0};
    p->periods = calloc(p->backend->periods, sizeof(*p->periods));
    if (!p->periods)
        return -ENOMEM;
    int64_t h = aether_memory_create_shared(p->config.buffer_bytes, prot);
    if (h < 0)
        return -ENOMEM;
    p->memory = (aether_handle_t)h;
    size_t size =
        SPA_ROUND_UP_N((size_t)p->config.buffer_bytes, AETHER_PAGE_SIZE);
    h = aether_map_any(0, p->memory, 0, size, prot);
    if (h < 0)
        return -ENOMEM;
    p->samples = (void *)(uintptr_t)h;
    if (snd_client_open(&p->client, p->endpoint))
        return -ENODEV;
    memcpy(args, &p->config, sizeof(p->config));
    if (snd_client_call(&p->client, SND_CONFIGURE, args, &reply) ||
        snd_client_call(&p->client, SND_PREPARE, args, &reply) ||
        snd_client_call(&p->client, SND_START, args, &reply))
        return -EIO;
    int fd = port_queue_open(p->client.queue, p->client.mapping);
    if (fd < 0)
        return -errno;
    p->replies =
        pw_loop_add_io(p->backend->loop, fd, SPA_IO_IN, true, completed, p);
    if (!p->replies) {
        close(fd);
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < p->backend->periods; i++) {
        p->periods[i].offset = i * p->config.period_bytes;
        if (p->capture)
            submit(p, NULL, p->config.period_bytes);
    }
    return flush_periods(p);
}

static void state_changed(void *data, enum pw_stream_state old,
                          enum pw_stream_state state, const char *error) {
    struct pcm *p = data;
    if (old == PW_STREAM_STATE_STREAMING)
        stop(p);
    if (state == PW_STREAM_STATE_STREAMING) {
        int res = start(p);
        if (res < 0) {
            stop(p);
            pw_stream_set_error(p->stream, res, "Cannot start Aether PCM");
        }
    } else if (state == PW_STREAM_STATE_ERROR)
        pw_log_error("PCM %u: %s", p->config.stream, error);
}

static int capture(struct pcm *p, struct pw_buffer *buf, struct spa_data *d) {
    size_t frames = d->maxsize / p->stride;
    if (buf->requested && buf->requested < frames)
        frames = buf->requested;
    size_t wanted = frames * p->stride;
    size_t copied = 0;
    while (copied < wanted && p->queued > p->unsent) {
        struct period *slot = &p->periods[p->head];
        if (slot->cookie)
            break;
        size_t n = SPA_MIN(wanted - copied, slot->size - slot->used);
        memcpy((uint8_t *)d->data + copied,
               p->samples + slot->offset + slot->used, n);
        copied += n;
        slot->used += n;
        if (slot->used == slot->size) {
            p->head = (p->head + 1) % p->backend->periods;
            p->queued--;
            submit(p, NULL, p->config.period_bytes);
        }
    }
    memset((uint8_t *)d->data + copied, 0, wanted - copied);
    d->chunk->offset = 0;
    d->chunk->stride = p->stride;
    d->chunk->size = wanted;
    buf->size = frames;
    return flush_periods(p);
}

static int playback(struct pcm *p, struct spa_data *d) {
    size_t offset = SPA_MIN(d->chunk->offset, d->maxsize);
    size_t size = SPA_MIN(d->chunk->size, d->maxsize - offset);
    size -= size % p->stride;
    while (size && p->queued < p->backend->periods) {
        size_t n = SPA_MIN(size, p->config.period_bytes);
        submit(p, (const uint8_t *)d->data + offset, n);
        offset += n;
        size -= n;
    }
    return flush_periods(p);
}

static void process(void *data) {
    struct pcm *p = data;
    struct pw_buffer *buf = pw_stream_dequeue_buffer(p->stream);
    if (!buf)
        return;
    struct spa_data *d = buf->buffer->datas;
    int res = 0;
    if (d->data && p->replies)
        res = p->capture ? capture(p, buf, d) : playback(p, d);
    pw_stream_queue_buffer(p->stream, buf);
    if (res < 0)
        pw_stream_set_error(p->stream, res, "Aether PCM queue failed");
}

static const struct pw_stream_events stream_events = {
    .version = PW_VERSION_STREAM_EVENTS,
    .state_changed = state_changed,
    .process = process};

static void detach(void *object) {
    struct pcm *p = object;
    while (p) {
        struct pcm *next = p->next;
        if (p->stream) {
            spa_hook_remove(&p->listener);
            pw_stream_destroy(p->stream);
        }
        stop(p);
        free(p);
        p = next;
    }
}

static int create_stream(struct pcm *p, const char *card,
                         const struct aether_snd_pcm_info *caps) {
    struct spa_audio_info_raw format = {0};
    int res = choose_format(p, caps, &format);
    if (res)
        return res;
    p->capture = caps->direction == SND_CAPTURE;
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_CLASS, p->capture ? "Audio/Source" : "Audio/Sink",
        PW_KEY_DEVICE_API, "aether", PW_KEY_DEVICE_NAME, card,
        PW_KEY_NODE_VIRTUAL, "false", PW_KEY_NODE_PAUSE_ON_IDLE, "true", NULL);
    if (!props)
        return -ENOMEM;
    pw_properties_setf(props, PW_KEY_NODE_NAME, "aether.%s.%u", card,
                       p->config.stream);
    pw_properties_setf(props, PW_KEY_NODE_DESCRIPTION, "Aether %s PCM %u", card,
                       p->config.stream);
    pw_properties_setf(props, PW_KEY_NODE_LATENCY, "%u/%u", p->backend->frames,
                       format.rate);
    pw_properties_setf(props, PW_KEY_AUDIO_RATE, "%u", format.rate);
    pw_properties_setf(props, PW_KEY_AUDIO_CHANNELS, "%u", format.channels);
    p->stream = pw_stream_new(
        p->backend->core, pw_properties_get(props, PW_KEY_NODE_NAME), props);
    if (!p->stream)
        return -errno;
    pw_stream_add_listener(p->stream, &p->listener, &stream_events, p);
    struct spa_pod_dynamic_builder builder;
    spa_pod_dynamic_builder_init(&builder, NULL, 0, sizeof(format));
    const struct spa_pod *param =
        spa_format_audio_raw_build(&builder.b, SPA_PARAM_EnumFormat, &format);
    res = param ? pw_stream_connect(
                      p->stream,
                      p->capture ? PW_DIRECTION_OUTPUT : PW_DIRECTION_INPUT,
                      PW_ID_ANY, PW_STREAM_FLAG_MAP_BUFFERS, &param, 1)
                : -ENOMEM;
    spa_pod_dynamic_builder_clean(&builder);
    return res;
}

static void *attach(void *data, const char *name, aether_handle_t endpoint) {
    struct backend *backend = data;
    struct snd_client query;
    if (snd_client_open(&query, endpoint))
        return NULL;
    struct snd_control reply;
    struct pcm *list = NULL;
    if (!snd_client_call(&query, SND_CARD_INFO, NULL, &reply) &&
        reply.arguments[0] <= UINT32_MAX) {
        for (uint32_t i = 0; i < reply.arguments[0]; i++) {
            struct aether_snd_pcm_info caps;
            if (snd_client_pcm_info(&query, i, &caps))
                break;
            struct pcm *p = calloc(1, sizeof(*p));
            if (!p)
                break;
            p->backend = backend;
            p->endpoint = endpoint;
            p->config.stream = i;
            int res = create_stream(p, name, &caps);
            if (res < 0) {
                pw_log_warn("%s PCM %u unavailable: %d", name, i, res);
                detach(p);
                continue;
            }
            p->next = list;
            list = p;
        }
    }
    snd_client_close(&query);
    return list;
}

static void refresh(void *data, int fd, uint32_t mask) {
    struct backend *b = data;
    int status = ambus_monitor_refresh(&b->cards);
    if (status)
        pw_log_warn("Sound enumeration failed: %d", status);
}

static void destroy(void *data) {
    struct backend *b = data;
    spa_hook_remove(&b->module_listener);
    spa_hook_remove(&b->context_listener);
    if (b->routes)
        pw_loop_destroy_source(b->loop, b->routes);
    if (b->watch)
        pw_loop_destroy_source(b->loop, b->watch);
    pcm_service_close(b->pcm);
    ambus_monitor_close(&b->cards);
    if (b->core)
        pw_core_disconnect(b->core);
    free(b);
}

static const struct pw_impl_module_events module_events = {
    .version = PW_VERSION_IMPL_MODULE_EVENTS, .destroy = destroy};

static void route(void *data, uint64_t count);
static void topology_changed(void *data, struct pw_global *global) {
    struct backend *b = data;
    if (b->routes && pw_global_is_type(global, PW_TYPE_INTERFACE_Port))
        pw_loop_signal_event(b->loop, b->routes);
}

static const struct pw_context_events context_events = {
    .version = PW_VERSION_CONTEXT_EVENTS,
    .destroy = destroy,
    .global_added = topology_changed,
    .global_removed = topology_changed};

int init_aether_sound(struct pw_impl_module *module, const char *args) {
    struct backend *b = calloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    b->context = pw_impl_module_get_context(module);
    b->loop = pw_context_get_main_loop(b->context);
    pw_impl_module_add_listener(module, &b->module_listener, &module_events, b);
    pw_context_add_listener(b->context, &b->context_listener, &context_events,
                            b);
    struct pw_properties *props = pw_properties_new_string(args ? args : "");
    if (!props)
        goto fail;
    b->rate = pw_properties_get_uint32(props, PW_KEY_AUDIO_RATE, 48000);
    b->channels = pw_properties_get_uint32(props, PW_KEY_AUDIO_CHANNELS, 2);
    b->frames = pw_properties_get_uint32(props, "period.frames", 512);
    b->periods = pw_properties_get_uint32(props, "periods", 4);
    bool autolink = pw_properties_get_bool(props, "auto.link", true);
    pw_properties_free(props);
    if (!b->frames || !b->periods || !b->channels || !b->rate)
        goto fail;
    b->core = pw_context_connect_self(b->context, NULL, 0);
    if (!b->core)
        goto fail;
    if (autolink && !(b->routes = pw_loop_add_event(b->loop, route, b)))
        goto fail;
    if (ambus_monitor_open(&b->cards, aether_entry_bootstrap()->endpoint,
                           SND_PREFIX, attach, detach, b))
        goto fail;
    struct device_port *port = &b->cards.notices;
    int fd = port_queue_open(port->queue, port->mapping);
    if (fd < 0)
        goto fail;
    b->watch = pw_loop_add_io(b->loop, fd, SPA_IO_IN, true, refresh, b);
    if (!b->watch) {
        close(fd);
        goto fail;
    }
    refresh(b, fd, SPA_IO_IN);
    b->pcm = pcm_service_open(b->context, b->core, b->rate, b->channels,
                              b->frames, b->periods);
    if (!b->pcm)
        pw_log_warn("Could not publish native PCM service");
    return 0;
fail:
    destroy(b);
    return -EIO;
}

/* A small default policy for systems without a separate session manager.
 * Defer linking until the registry has finished publishing the port set. */
struct route {
    struct pw_context *context;
    struct pw_impl_port *stream, *device;
    const char *target, *channel;
    enum pw_direction direction;
    unsigned score;
};

static int match_port(void *data, struct pw_global *global) {
    struct route *r = data;
    if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Port))
        return 0;
    struct pw_impl_port *port = pw_global_get_object(global);
    if (pw_impl_port_get_direction(port) == r->direction)
        return 0;
    const struct pw_properties *pp = pw_impl_port_get_properties(port);
    const struct pw_properties *np =
        pw_impl_node_get_properties(pw_impl_port_get_node(port));
    const char *device =
        r->direction == PW_DIRECTION_OUTPUT ? "Audio/Sink" : "Audio/Source";
    if (!spa_streq(pw_properties_get(np, PW_KEY_MEDIA_CLASS), device) ||
        pw_properties_get_bool(pp, PW_KEY_PORT_MONITOR, false))
        return 0;
    if (r->target &&
        !spa_streq(r->target, pw_properties_get(np, PW_KEY_NODE_NAME)) &&
        !spa_streq(r->target, pw_properties_get(np, PW_KEY_OBJECT_SERIAL)) &&
        !spa_streq(r->target, pw_properties_get(np, PW_KEY_OBJECT_ID)))
        return 0;
    const char *channel = pw_properties_get(pp, PW_KEY_AUDIO_CHANNEL);
    unsigned score =
        r->channel && spa_streq(r->channel, channel)                  ? 3
        : pw_impl_port_get_id(r->stream) == pw_impl_port_get_id(port) ? 2
                                                                      : 1;
    if (score > r->score) {
        r->score = score;
        r->device = port;
    }
    return 0;
}

static int connect_port(void *data, struct pw_global *global) {
    if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Port))
        return 0;
    struct pw_impl_port *port = pw_global_get_object(global);
    if (pw_impl_port_is_linked(port))
        return 0;
    const struct pw_properties *np =
        pw_impl_node_get_properties(pw_impl_port_get_node(port));
    enum pw_direction direction = pw_impl_port_get_direction(port);
    const char *stream = direction == PW_DIRECTION_OUTPUT
                             ? "Stream/Output/Audio"
                             : "Stream/Input/Audio";
    if (!spa_streq(pw_properties_get(np, PW_KEY_MEDIA_CLASS), stream) ||
        !pw_properties_get_bool(np, PW_KEY_NODE_AUTOCONNECT, false))
        return 0;
    struct route r = {.context = data,
                      .stream = port,
                      .direction = direction,
                      .channel =
                          pw_properties_get(pw_impl_port_get_properties(port),
                                            PW_KEY_AUDIO_CHANNEL),
                      .target = pw_properties_get(np, PW_KEY_TARGET_OBJECT)};
    if (!r.target)
        r.target = pw_properties_get(np, "node.target");
    pw_context_for_each_global(r.context, match_port, &r);
    if (!r.device)
        return 0;
    struct pw_impl_link *link = pw_context_create_link(
        r.context, direction == PW_DIRECTION_OUTPUT ? port : r.device,
        direction == PW_DIRECTION_INPUT ? port : r.device, NULL, NULL, 0);
    if (!link)
        pw_log_warn("Cannot link stream: %d", errno);
    else if (pw_impl_link_register(link, NULL) < 0)
        pw_impl_link_destroy(link);
    return 0;
}

static void route(void *data, uint64_t count) {
    struct backend *b = data;
    pw_context_for_each_global(b->context, connect_port, b->context);
}
