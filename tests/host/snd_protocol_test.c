#include <assert.h>
#include <string.h>
#include <snd.h>

int aether_channel_send(aether_handle_t channel,
                        const struct aether_message *message) {
    (void)channel;
    (void)message;
    return AETHER_OK;
}

int main(void) {
    struct aether_snd_pcm_info info = {.formats = UINT64_C(1) << SND_S16,
                                       .rates = UINT64_C(1) << 7,
                                       .direction = SND_PLAYBACK,
                                       .channels_min = 1,
                                       .channels_max = 8};
    struct snd_config config = {.buffer_bytes = 4096,
                                .period_bytes = 1024,
                                .rate = 48000,
                                .channels = 2,
                                .format = SND_S16};
    assert(snd_config_validate(&info, &config) == AETHER_OK);
    config.period_bytes = 1000;
    assert(snd_config_validate(&info, &config) == AETHER_INVALID);
    config.period_bytes = 1024;
    config.rate = 44100;
    assert(snd_config_validate(&info, &config) == AETHER_INVALID);
    config.rate = 48000;
    config.format = 63;
    assert(snd_config_validate(&info, &config) == AETHER_INVALID);
    assert(snd_format_bits(SND_S24_3) == 24);
    assert(snd_format_bits(UINT32_MAX) == 0);

    struct snd_control control = {.version = SND_VERSION,
                                  .operation = SND_TRANSFER,
                                  .arguments = {3, 4096}};
    struct aether_completion completion = {.control_length = sizeof(control)};
    memcpy(completion.control, &control, sizeof(control));
    struct snd_control decoded;
    assert(snd_decode(&completion, &decoded) == AETHER_OK);
    assert(decoded.arguments[1] == 4096);
    control.operation = SND_ENQUEUE + 1;
    memcpy(completion.control, &control, sizeof(control));
    assert(snd_decode(&completion, &decoded) == AETHER_INVALID);
    return 0;
}
