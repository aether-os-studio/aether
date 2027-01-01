#include "audio.h"
#include <aether/boot.h>
#include <aether/syscall.h>
#include <stdatomic.h>
#include <string.h>

int media_audio_open(struct media_audio *audio) {
    *audio = (struct media_audio){0};
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot)
        return AETHER_BAD_HANDLE;
    int status = device_connect(&audio->session, boot->endpoint, PW_PCM_SERVICE,
                                PW_PCM_VERSION, 0, 0);
    if (status)
        return status;
    struct device_rpc rpc = {.method = PW_PCM_INFO};
    status = device_control(&audio->session, &rpc);
    for (unsigned i = 0; !status && i < 4; ++i)
        if (!rpc.arg[i] || rpc.arg[i] > UINT32_MAX)
            status = AETHER_INVALID;
    if (status) {
        device_disconnect(&audio->session);
        return status;
    }
    audio->rate = rpc.arg[0];
    audio->channels = rpc.arg[1];
    audio->frames = rpc.arg[2];
    audio->periods = rpc.arg[3];
    audio->directions = rpc.arg[4];
    return AETHER_OK;
}

int media_audio_configure(struct media_audio *audio, bool capture,
                          enum pw_pcm_format format, uint32_t rate,
                          uint32_t channels, size_t buffer_frames) {
    if (!(audio->directions & (capture ? PW_PCM_INPUT : PW_PCM_OUTPUT)))
        return AETHER_NOT_FOUND;
    size_t bytes;
    if (__builtin_mul_overflow(buffer_frames, (size_t)channels, &bytes) ||
        __builtin_mul_overflow(bytes, format == PW_PCM_S16 ? 2u : 4u, &bytes))
        return AETHER_LIMIT;
    int status = device_attach(&audio->session, 0,
                               capture ? DEVICE_FROM_DRIVER : DEVICE_TO_DRIVER,
                               bytes, &audio->lane);
    if (status)
        return status;
    struct device_rpc rpc = {.method = PW_PCM_CONFIGURE,
                             .arg = {rate, channels, format}};
    status = device_control(&audio->session, &rpc);
    if (status) {
        device_detach(&audio->session, 0);
        audio->lane = NULL;
    }
    return status;
}

static int wait_for_audio(struct media_audio *audio) {
    struct aether_futex_wait words[DEVICE_WAIT_WORDS + 1];
    int status = device_arm(audio->lane, words);
    if (status)
        return status;
    words[DEVICE_WAIT_WORDS] = (struct aether_futex_wait){
        .address = (uintptr_t)&audio->stopping, .expected = 0};
    uint64_t deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + DEVICE_TIMEOUT_NS;
    status = aether_futex_wait_many(words, DEVICE_WAIT_WORDS + 1, deadline);
    device_disarm(audio->lane);
    if (status == AETHER_BUSY || status == AETHER_INTERRUPTED)
        return AETHER_OK;
    return status;
}

int media_audio_transfer(struct media_audio *audio, void *data, size_t length) {
    uint8_t *cursor = data;
    while (length) {
        if (atomic_load(&audio->stopping))
            return AETHER_INTERRUPTED;
        size_t count;
        void *span;
        int status = device_span(audio->lane, &span, &count);
        if (status == AETHER_BUSY) {
            status = wait_for_audio(audio);
            if (status)
                return status;
            continue;
        }
        if (status)
            return status;
        if (count > length)
            count = length;
        if (audio->lane->producer)
            memcpy(span, cursor, count);
        else
            memcpy(cursor, span, count);
        status = device_advance(audio->lane, count);
        if (status)
            return status;
        length -= count;
        cursor += count;
    }
    return AETHER_OK;
}

void media_audio_stop(struct media_audio *audio) {
    atomic_store(&audio->stopping, 1);
    (void)aether_futex_wake((const uint32_t *)&audio->stopping, 1);
}

void media_audio_close(struct media_audio *audio) {
    device_disconnect(&audio->session);
    audio->lane = NULL;
}
