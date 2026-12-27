#include <snd.h>
#include <aether/string.h>

const uint32_t snd_rates[14] = {
    5512,  8000,  11025, 16000, 22050,  32000,  44100,
    48000, 64000, 88200, 96000, 176400, 192000, 384000,
};

unsigned int snd_format_bits(uint32_t format) {
    static const uint8_t widths[] = {
        4,  8,  8,  8,  8,  16, 16, 24, 24, 24, 24, 24, 24,
        32, 32, 32, 32, 32, 32, 32, 64, 8,  16, 32, 32,
    };
    return format < sizeof(widths) ? widths[format] : 0;
}

int snd_config_validate(const struct aether_snd_pcm_info *info,
                        const struct snd_config *config) {
    if (!info || !config || config->format >= 64 ||
        !(info->formats & (UINT64_C(1) << config->format)) ||
        !config->channels || config->channels < info->channels_min ||
        config->channels > info->channels_max)
        return AETHER_INVALID;
    size_t rate;
    for (rate = 0; rate < sizeof(snd_rates) / sizeof(snd_rates[0]); ++rate)
        if (snd_rates[rate] == config->rate)
            break;
    if (rate == sizeof(snd_rates) / sizeof(snd_rates[0]) ||
        !(info->rates & (UINT64_C(1) << rate)))
        return AETHER_INVALID;
    unsigned int bits = snd_format_bits(config->format) * config->channels;
    if (!bits || bits % 8 || !config->period_bytes ||
        config->period_bytes % (bits / 8) ||
        config->buffer_bytes < config->period_bytes ||
        config->buffer_bytes % config->period_bytes)
        return AETHER_INVALID;
    return AETHER_OK;
}

int snd_decode(const struct aether_completion *completion,
               struct snd_control *control) {
    if (!completion || !control ||
        completion->control_length != sizeof(*control))
        return AETHER_INVALID;
    memcpy(control, completion->control, sizeof(*control));
    if (control->version != SND_VERSION)
        return AETHER_NOT_SUPPORTED;
    if (control->operation < SND_CONNECT || control->operation > SND_ENQUEUE ||
        control->flags)
        return AETHER_INVALID;
    return AETHER_OK;
}

int snd_send(aether_handle_t channel, const struct snd_control *control,
             aether_handle_t memory, uint32_t rights, uint64_t offset,
             uint64_t length, uint64_t cookie) {
    if (!control || control->version != SND_VERSION ||
        control->operation < SND_CONNECT || control->operation > SND_ENQUEUE ||
        control->flags || (!memory && (rights || offset || length)) ||
        (rights & ~(uint32_t)AETHER_RIGHT_ALL) != 0)
        return AETHER_INVALID;
    struct aether_message message = {.memory = memory,
                                     .offset = offset,
                                     .length = length,
                                     .cookie = cookie,
                                     .rights = memory ? rights : 0,
                                     .control_length = sizeof(*control)};
    memcpy(message.control, control, sizeof(*control));
    return aether_channel_send(channel, &message);
}
