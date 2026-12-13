#include <alsa/asoundlib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int result, const char *operation) {
    if (result < 0) {
        fprintf(stderr, "alsa-lib: %s: %s\n", operation, snd_strerror(result));
        exit(1);
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "--samples") == 0 ||
                      strcmp(argv[1], "--wav-samples") == 0)) {
        if (strcmp(argv[1], "--wav-samples") == 0) {
            /* Little-endian stereo S16, one second at 48000 Hz. */
            const uint32_t header[] = {
                0x46464952, 192036, 0x45564157, 0x20746d66, 16,    0x00020001,
                48000,      192000, 0x00100004, 0x61746164, 192000};
            if (fwrite(header, sizeof(header), 1, stdout) != 1)
                return 1;
        }
        int16_t samples[512];
        for (unsigned int frame = 0; frame < 48000; frame += 256) {
            unsigned int frames = 48000 - frame;
            if (frames > 256)
                frames = 256;
            for (unsigned int i = 0; i < frames; ++i) {
                int16_t value = ((frame + i) * 880 / 48000) & 1 ? 8192 : -8192;
                samples[i * 2] = samples[i * 2 + 1] = value;
            }
            if (fwrite(samples, sizeof(samples[0]) * 2, frames, stdout) !=
                frames)
                return 1;
        }
        return fflush(stdout) != 0;
    }
    snd_ctl_t *control;
    check(snd_ctl_open(&control, "hw:0", 0), "open control");
    snd_ctl_elem_list_t *elements;
    snd_ctl_elem_list_alloca(&elements);
    check(snd_ctl_elem_list(control, elements), "enumerate controls");
    snd_ctl_close(control);

    snd_pcm_t *pcm;
    check(snd_pcm_open(&pcm, "hw:0,0", SND_PCM_STREAM_PLAYBACK, 0), "open PCM");
    snd_pcm_hw_params_t *params;
    snd_pcm_hw_params_alloca(&params);
    check(snd_pcm_hw_params_any(pcm, params), "hardware constraints");
    check(snd_pcm_hw_params_set_access(pcm, params,
                                       SND_PCM_ACCESS_RW_INTERLEAVED),
          "interleaved access");
    check(snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE),
          "sample format");
    check(snd_pcm_hw_params_set_channels(pcm, params, 2), "channels");
    check(snd_pcm_hw_params_set_rate(pcm, params, 48000, 0), "sample rate");
    snd_pcm_uframes_t period = 256, buffer = 1024;
    check(snd_pcm_hw_params_set_period_size_near(pcm, params, &period, NULL),
          "period size");
    check(snd_pcm_hw_params_set_buffer_size_near(pcm, params, &buffer),
          "buffer size");
    check(snd_pcm_hw_params(pcm, params), "apply hardware parameters");
    check(snd_pcm_prepare(pcm), "prepare");
    int16_t samples[512];
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i)
        samples[i] = (i & 32) ? 4096 : -4096;
    for (unsigned int i = 0; i < 16; ++i) {
        snd_pcm_sframes_t frames = snd_pcm_writei(pcm, samples, 256);
        check((int)frames, "write interleaved samples");
        if (frames != 256)
            return 1;
    }
    check(snd_pcm_drain(pcm), "drain");
    check(snd_pcm_close(pcm), "close");
    puts("alsa-lib: hardware negotiation and PCM playback passed");
    return 0;
}
