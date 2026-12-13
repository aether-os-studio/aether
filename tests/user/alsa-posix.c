#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/types.h>
#include <linux/posix_types.h>
#include <poll.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#define _STDLIB_H 1
#define __linux__ 1
#include <sound/asound.h>
#undef __linux__
#undef _STDLIB_H

static void check(int condition, const char *what) {
    if (!condition) {
        perror(what);
        exit(1);
    }
}

static struct snd_interval *interval(struct snd_pcm_hw_params *params,
                                     unsigned int parameter) {
    return &params->intervals[parameter - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static void exact(struct snd_pcm_hw_params *params, unsigned int parameter,
                  unsigned int value) {
    *interval(params, parameter) =
        (struct snd_interval){.min = value, .max = value, .integer = 1};
}

int main(void) {
    int control = -1;
    for (size_t attempt = 0; attempt < 50 && control < 0; ++attempt) {
        control = open("/dev/snd/controlC0", O_RDONLY);
        if (control < 0) {
            const struct timespec delay = {.tv_nsec = 100000000};
            (void)nanosleep(&delay, NULL);
        }
    }
    check(control >= 0, "open ALSA control device");
    struct snd_ctl_card_info card;
    check(ioctl(control, SNDRV_CTL_IOCTL_CARD_INFO, &card) == 0,
          "ALSA card info");
    int device = -1;
    check(ioctl(control, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &device) == 0,
          "ALSA PCM discovery ioctl");
    if (device < 0) {
        fprintf(stderr, "ALSA card %d reports no PCM devices\n", card.card);
        return 1;
    }
    struct snd_pcm_info card_pcm = {.device = (unsigned int)device,
                                    .stream = SNDRV_PCM_STREAM_PLAYBACK};
    check(ioctl(control, SNDRV_CTL_IOCTL_PCM_INFO, &card_pcm) == 0,
          "ALSA PCM info");
    close(control);

    char path[64];
    int length = snprintf(path, sizeof(path), "/dev/snd/pcmC0D%up", device);
    check(length > 0 && (size_t)length < sizeof(path), "ALSA PCM path");
    int pcm = open(path, O_WRONLY);
    check(pcm >= 0, "open ALSA playback stream");
    int version = 0;
    check(ioctl(pcm, SNDRV_PCM_IOCTL_PVERSION, &version) == 0 &&
              version == SNDRV_PCM_VERSION,
          "ALSA PCM protocol version");
    struct snd_pcm_info info;
    check(ioctl(pcm, SNDRV_PCM_IOCTL_INFO, &info) == 0, "ALSA PCM stream info");
    struct snd_pcm_sync_ptr sync = {.flags = SNDRV_PCM_SYNC_PTR_APPL |
                                             SNDRV_PCM_SYNC_PTR_AVAIL_MIN};
    check(ioctl(pcm, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) == 0 &&
              sync.s.status.state == SNDRV_PCM_STATE_OPEN,
          "ALSA initial status synchronization");

    struct snd_pcm_hw_params params = {0};
    params.masks[SNDRV_PCM_HW_PARAM_ACCESS].bits[0] =
        UINT32_C(1) << SNDRV_PCM_ACCESS_RW_INTERLEAVED;
    params.masks[SNDRV_PCM_HW_PARAM_FORMAT].bits[0] =
        UINT32_C(1) << SNDRV_PCM_FORMAT_S16_LE;
    params.masks[SNDRV_PCM_HW_PARAM_SUBFORMAT].bits[0] =
        UINT32_C(1) << SNDRV_PCM_SUBFORMAT_STD;
    exact(&params, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
    exact(&params, SNDRV_PCM_HW_PARAM_RATE, 48000);
    exact(&params, SNDRV_PCM_HW_PARAM_SAMPLE_BITS, 16);
    exact(&params, SNDRV_PCM_HW_PARAM_FRAME_BITS, 32);
    exact(&params, SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 1024);
    exact(&params, SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 4096);
    exact(&params, SNDRV_PCM_HW_PARAM_PERIODS, 4);
    check(ioctl(pcm, SNDRV_PCM_IOCTL_HW_REFINE, &params) == 0,
          "ALSA hardware refine");
    check(ioctl(pcm, SNDRV_PCM_IOCTL_HW_PARAMS, &params) == 0,
          "ALSA hardware params");
    struct snd_pcm_sw_params software = {
        .start_threshold = LONG_MAX, .avail_min = 1, .boundary = 1024 * 1024};
    check(ioctl(pcm, SNDRV_PCM_IOCTL_SW_PARAMS, &software) == 0,
          "ALSA software params");
    check(ioctl(pcm, SNDRV_PCM_IOCTL_PREPARE, NULL) == 0, "ALSA prepare");
    int16_t samples[512];
    for (size_t index = 0; index < sizeof(samples) / sizeof(samples[0]);
         ++index)
        samples[index] = (index & 32U) != 0 ? 4096 : -4096;
    check(fcntl(pcm, F_SETFL, O_NONBLOCK) == 0, "ALSA nonblocking mode");
    struct pollfd writable = {.fd = pcm, .events = POLLOUT};
    check(poll(&writable, 1, 0) == 1 && (writable.revents & POLLOUT),
          "ALSA prepared buffer is writable");
    for (size_t period = 0; period < 3; ++period)
        check(write(pcm, samples, sizeof(samples)) == (ssize_t)sizeof(samples),
              "ALSA nonblocking prefill");
    int16_t partial[1024] = {0};
    check(write(pcm, partial, sizeof(partial)) == (ssize_t)sizeof(samples),
          "ALSA partial write is bounded by free buffer space");
    check(poll(&writable, 1, 0) == 0 &&
              write(pcm, samples, sizeof(samples)) == -1 && errno == EAGAIN,
          "ALSA full nonblocking buffer is not writable and returns EAGAIN");
    check(ioctl(pcm, SNDRV_PCM_IOCTL_DROP, NULL) == 0 &&
              ioctl(pcm, SNDRV_PCM_IOCTL_PREPARE, NULL) == 0 &&
              fcntl(pcm, F_SETFL, 0) == 0,
          "ALSA discard nonblocking prefill");
    check(write(pcm, samples, sizeof(samples)) == (ssize_t)sizeof(samples),
          "ALSA PCM write");
    check(ioctl(pcm, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) == 0 &&
              sync.s.status.state == SNDRV_PCM_STATE_PREPARED &&
              sync.s.status.hw_ptr == 0 && sync.c.control.appl_ptr == 256,
          "ALSA prefill stays prepared until start");
    check(ioctl(pcm, SNDRV_PCM_IOCTL_START, NULL) == 0, "ALSA start");
    struct snd_pcm_channel_info channel = {.channel = 1};
    check(ioctl(pcm, SNDRV_PCM_IOCTL_CHANNEL_INFO, &channel) == 0 &&
              channel.first == 16 && channel.step == 32,
          "ALSA interleaved channel layout");
    struct snd_xferi transfer = {.buf = samples, .frames = 256};
    check(ioctl(pcm, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &transfer) == 0 &&
              transfer.result == 256,
          "ALSA writei marshals sample data");
    for (size_t attempt = 0; attempt < 100; ++attempt) {
        check(ioctl(pcm, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) == 0,
              "ALSA hardware position synchronization");
        if (sync.s.status.hw_ptr == 512)
            break;
        const struct timespec delay = {.tv_nsec = 1000000};
        (void)nanosleep(&delay, NULL);
    }
    check(sync.s.status.state == SNDRV_PCM_STATE_RUNNING &&
              sync.s.status.hw_ptr == 512 && sync.c.control.appl_ptr == 512,
          "ALSA completed frame position");
    transfer.frames = 0;
    check(ioctl(pcm, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &transfer) == 0 &&
              transfer.result == 0,
          "ALSA empty writei");
    check(ioctl(pcm, SNDRV_PCM_IOCTL_DROP, NULL) == 0 &&
              ioctl(pcm, SNDRV_PCM_IOCTL_PREPARE, NULL) == 0 &&
              ioctl(pcm, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) == 0 &&
              sync.s.status.state == SNDRV_PCM_STATE_PREPARED &&
              sync.s.status.hw_ptr == 0 && sync.c.control.appl_ptr == 0,
          "ALSA drop then prepare resets positions and retains parameters");
    check(write(pcm, samples, sizeof(samples)) == (ssize_t)sizeof(samples) &&
              ioctl(pcm, SNDRV_PCM_IOCTL_DROP, NULL) == 0 &&
              ioctl(pcm, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) == 0 &&
              sync.s.status.state == SNDRV_PCM_STATE_SETUP &&
              sync.s.status.hw_ptr == 0 && sync.c.control.appl_ptr == 0 &&
              ioctl(pcm, SNDRV_PCM_IOCTL_PREPARE, NULL) == 0,
          "ALSA drop discards prefill without starting hardware");
    check(write(pcm, samples, sizeof(samples)) == (ssize_t)sizeof(samples),
          "ALSA prefill before repeated prepare");
    check(ioctl(pcm, SNDRV_PCM_IOCTL_PREPARE, NULL) == 0,
          "ALSA repeated prepare command");
    check(ioctl(pcm, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) == 0 &&
              sync.s.status.hw_ptr == 0 && sync.c.control.appl_ptr == 0,
          "ALSA repeated prepare discards old queued buffers");
    check(write(pcm, samples, sizeof(samples)) == (ssize_t)sizeof(samples) &&
              ioctl(pcm, SNDRV_PCM_IOCTL_HW_PARAMS, &params) == 0 &&
              ioctl(pcm, SNDRV_PCM_IOCTL_PREPARE, NULL) == 0 &&
              ioctl(pcm, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) == 0 &&
              sync.s.status.hw_ptr == 0 && sync.c.control.appl_ptr == 0,
          "ALSA reconfiguration collects old completions before reset");
    check(write(pcm, samples, sizeof(samples)) == (ssize_t)sizeof(samples) &&
              ioctl(pcm, SNDRV_PCM_IOCTL_HW_FREE, NULL) == 0 &&
              ioctl(pcm, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) == 0 &&
              sync.s.status.state == SNDRV_PCM_STATE_OPEN,
          "ALSA hardware free discards prepared buffers");
    close(pcm);
    puts("alsa: POSIX discovery, ioctls, and PCM playback passed");
    return 0;
}
