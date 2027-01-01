#include "SDL_internal.h"
#include "audio/SDL_sysaudio.h"
#include "audio.h"
#include <limits.h>

struct SDL_PrivateAudioData {
    struct media_audio pcm;
    Uint8 *samples;
};

static bool audio_error(int status) {
    return SDL_SetError("Aether PipeWire stream failed (%d)", status);
}

static void close_device(SDL_AudioDevice *device) {
    struct SDL_PrivateAudioData *data = device->hidden;
    if (!data)
        return;
    if (data->pcm.session.channel)
        media_audio_close(&data->pcm);
    SDL_free(data->samples);
    SDL_free(data);
    device->hidden = NULL;
}

static bool open_device(SDL_AudioDevice *device) {
    struct SDL_PrivateAudioData *data = SDL_calloc(1, sizeof(*data));
    if (!data)
        return false;
    device->hidden = data;
    struct media_audio *pcm = &data->pcm;
    int status = media_audio_open(pcm);
    if (status)
        return audio_error(status);
    if (pcm->rate > INT_MAX || pcm->channels > INT_MAX / sizeof(float) ||
        pcm->frames > INT_MAX / sizeof(float) / pcm->channels)
        return audio_error(AETHER_LIMIT);
    device->spec = (SDL_AudioSpec){.format = SDL_AUDIO_F32,
                                   .freq = (int)pcm->rate,
                                   .channels = (int)pcm->channels};
    device->sample_frames = (int)pcm->frames;
    SDL_UpdatedAudioDeviceFormat(device);
    if (!device->recording) {
        data->samples = SDL_malloc(device->buffer_size);
        if (!data->samples)
            return false;
    }
    status = media_audio_configure(pcm, device->recording, PW_PCM_F32,
                                   pcm->rate, pcm->channels,
                                   (size_t)pcm->frames * pcm->periods);
    return status == AETHER_OK || audio_error(status);
}

static Uint8 *get_buffer(SDL_AudioDevice *device, int *length) {
    *length = device->buffer_size;
    return device->hidden->samples;
}

static bool play_device(SDL_AudioDevice *device, const Uint8 *buffer,
                        int length) {
    int status =
        media_audio_transfer(&device->hidden->pcm, (void *)buffer, length);
    return status == AETHER_OK || audio_error(status);
}

static int record_device(SDL_AudioDevice *device, void *buffer, int length) {
    int status = media_audio_transfer(&device->hidden->pcm, buffer, length);
    if (!status)
        return length;
    audio_error(status);
    return -1;
}

static bool init_audio(SDL_AudioDriverImpl *impl) {
    struct media_audio pcm;
    int status = media_audio_open(&pcm);
    if (status)
        return audio_error(status);
    unsigned directions = pcm.directions;
    media_audio_close(&pcm);
    if (!(directions & PW_PCM_OUTPUT))
        return SDL_SetError("PipeWire has no playback device");
    impl->OpenDevice = open_device;
    impl->CloseDevice = close_device;
    impl->GetDeviceBuf = get_buffer;
    impl->PlayDevice = play_device;
    impl->OnlyHasDefaultPlaybackDevice = true;
    if (directions & PW_PCM_INPUT) {
        impl->HasRecordingSupport = true;
        impl->OnlyHasDefaultRecordingDevice = true;
        impl->RecordDevice = record_device;
    }
    return true;
}

AudioBootStrap PRIVATEAUDIO_bootstrap = {"pipewire", "Aether PipeWire",
                                         init_audio, false, false};
