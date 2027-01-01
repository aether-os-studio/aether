#ifndef AETHER_MEDIA_AUDIO_H
#define AETHER_MEDIA_AUDIO_H
#include "pcm.h"

struct media_audio {
    struct device_session session;
    struct device_lane *lane;
    uint32_t rate, channels, frames, periods;
    unsigned directions;
    _Atomic uint32_t stopping;
};

int media_audio_open(struct media_audio *audio);
int media_audio_configure(struct media_audio *audio, bool capture,
                          enum pw_pcm_format format, uint32_t rate,
                          uint32_t channels, size_t buffer_frames);
int media_audio_transfer(struct media_audio *audio, void *data, size_t length);
void media_audio_stop(struct media_audio *audio);
void media_audio_close(struct media_audio *audio);
#endif
