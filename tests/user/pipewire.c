#include <aether/syscall.h>
#include <pthread.h>
#include <aether/boot.h>
#include <aether/ambus.h>
#include <snd.h>
#include <spa/param/audio/format-utils.h>
#include <pipewire/pipewire.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHECK(test)                                                            \
    do {                                                                       \
        if (!(test))                                                           \
            fail(__LINE__);                                                    \
    } while (0)
static void fail(int line) {
    char text[96];
    int n = snprintf(text, sizeof(text), "pipewire: line %d failed (%d)", line,
                     errno);
    (void)aether_log_print(AETHER_LOG_ERROR, text, (size_t)n);
    _exit(1);
}
static struct pw_main_loop *loop;
static int seq;
static bool found, sink, source;
static unsigned played, recorded;
static void check_audio(void) {
    if (played >= 12 && recorded >= 12 && sink && source && found)
        pw_main_loop_quit(loop);
}
static void process(void *data) {
    struct pw_stream *stream = *(struct pw_stream **)data;
    struct pw_buffer *buf = pw_stream_dequeue_buffer(stream);
    if (!buf)
        return;
    struct spa_data *d = buf->buffer->datas;
    CHECK(d->data && d->chunk);
    if (!strcmp(pw_stream_get_name(stream), "playback")) {
        uint32_t frames = d->maxsize / 4;
        if (buf->requested && buf->requested < frames)
            frames = (uint32_t)buf->requested;
        int16_t *samples = d->data;
        for (uint32_t i = 0; i < frames; ++i)
            samples[2 * i] = samples[2 * i + 1] = (i & 32U) ? 1024 : -1024;
        d->chunk->offset = 0;
        d->chunk->stride = 4;
        d->chunk->size = frames * 4;
        buf->size = frames;
        played++;
    } else if (d->chunk->size)
        recorded++;
    CHECK(pw_stream_queue_buffer(stream, buf) >= 0);
    check_audio();
}
static const struct pw_stream_events stream_events = {
    .version = PW_VERSION_STREAM_EVENTS, .process = process};

static void global(void *data, uint32_t id, uint32_t permissions,
                   const char *type, uint32_t version,
                   const struct spa_dict *props) {
    (void)data;
    (void)permissions;
    (void)id;
    (void)version;
    if (props && !strcmp(type, PW_TYPE_INTERFACE_Node)) {
        const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (name) {
            (void)aether_log_print(AETHER_LOG_INFO, name, strlen(name));
            const char *role = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
            if (role && !strcmp(role, "Audio/Sink"))
                sink = true;
            if (role && !strcmp(role, "Audio/Source"))
                source = true;
        }
    }
}
static void done(void *data, uint32_t id, int value) {
    (void)data;
    if (id == PW_ID_CORE && value == seq)
        found = true;
}
static void error(void *data, uint32_t id, int value, int res,
                  const char *msg) {
    (void)data;
    (void)id;
    (void)value;
    (void)res;
    (void)aether_log_print(AETHER_LOG_ERROR, msg, strlen(msg));
    fail(__LINE__);
}
static const struct pw_core_events core_events = {
    .version = PW_VERSION_CORE_EVENTS, .done = done, .error = error};
static const struct pw_registry_events registry_events = {
    .version = PW_VERSION_REGISTRY_EVENTS, .global = global};
int port_main(int argc, char **argv, char **envp) {
    (void)envp;
    pw_init(&argc, &argv);
    loop = pw_main_loop_new(NULL);
    CHECK(loop);
    struct pw_context *ctx =
        pw_context_new(pw_main_loop_get_loop(loop), NULL, 0);
    CHECK(ctx);
    struct pw_core *core = pw_context_connect(ctx, NULL, 0);
    CHECK(core);
    struct spa_hook hook = {0}, reg_hook = {0};
    pw_core_add_listener(core, &hook, &core_events, NULL);
    struct pw_registry *registry =
        pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    CHECK(registry);
    pw_registry_add_listener(registry, &reg_hook, &registry_events, NULL);
    struct pw_stream *streams[2];
    struct spa_hook listeners[2] = {0};
    struct spa_audio_info_raw format = {
        .format = SPA_AUDIO_FORMAT_S16,
        .channels = 2,
        .rate = 48000,
        .position = {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR}};
    uint8_t bytes[sizeof(format) + 128];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(bytes, sizeof(bytes));
    const struct spa_pod *param =
        spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &format);
    CHECK(param);
    for (unsigned i = 0; i < 2; i++) {
        streams[i] = pw_stream_new(core, i ? "capture" : "playback", NULL);
        CHECK(streams[i]);
        pw_stream_add_listener(streams[i], &listeners[i], &stream_events,
                               &streams[i]);
        CHECK(!pw_stream_connect(
            streams[i], i ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT, PW_ID_ANY,
            PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, &param,
            1));
    }
    seq = pw_core_sync(core, PW_ID_CORE, 0);
    CHECK(seq >= 0);
    pw_main_loop_run(loop);
    CHECK(found && sink && source);
    int64_t endpoint = ambus_resolve(aether_entry_bootstrap()->endpoint,
                                     "sound/0", UINT64_C(5000000000));
    CHECK(endpoint >= 0);
    struct snd_client query;
    CHECK(!snd_client_open(&query, (aether_handle_t)endpoint));
    aether_destroy_handle((aether_handle_t)endpoint);
    struct snd_control reply;
    CHECK(!snd_client_call(&query, SND_CARD_INFO, NULL, &reply));
    uint64_t count = reply.arguments[0];
    bool complete[2] = {false};
    for (uint32_t i = 0; i < count; ++i) {
        struct aether_snd_pcm_info caps;
        CHECK(!snd_client_pcm_info(&query, i, &caps));
        uint64_t args[SND_SLOTS] = {i};
        CHECK(!snd_client_call(&query, SND_STATUS, args, &reply));
        CHECK(caps.direction < 2);
        if (reply.arguments[0] == SND_RUNNING && reply.arguments[1])
            complete[caps.direction] = true;
    }
    CHECK(complete[SND_PLAYBACK] && complete[SND_CAPTURE]);
    snd_client_close(&query);
    for (unsigned i = 0; i < 2; i++)
        pw_stream_destroy(streams[i]);
    pw_proxy_destroy((struct pw_proxy *)registry);
    pw_core_disconnect(core);
    pw_context_destroy(ctx);
    pw_main_loop_destroy(loop);
    pw_deinit();
    const char message[] = "pipewire: native playback and capture passed";
    (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1);
    return 0;
}
