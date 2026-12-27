#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/device.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <snd.h>

static int fail(int result) {
    return result == AETHER_OK ? AETHER_FAULT : result;
}

int aether_main(const struct aether_bootstrap *boot) {
    if (!boot || !boot->endpoint)
        return AETHER_INVALID;
    int64_t endpoint =
        ambus_resolve(boot->endpoint, "sound/0", UINT64_C(5000000000));
    if (endpoint < 0)
        return (int)endpoint;
    struct snd_client client;
    int result = snd_client_open(&client, (aether_handle_t)endpoint);
    (void)aether_destroy_handle((aether_handle_t)endpoint);
    if (result != AETHER_OK)
        return result;
    struct snd_control response;
    result = snd_client_call(&client, SND_CARD_INFO, NULL, &response);
    if (result != AETHER_OK || response.arguments[0] == 0) {
        snd_client_close(&client);
        return fail(result);
    }
    uint32_t stream_count = (uint32_t)response.arguments[0];
    struct aether_snd_pcm_info info = {0};
    uint32_t stream = stream_count;
    for (uint32_t index = 0; index < stream_count; ++index) {
        uint64_t arguments[SND_SLOTS] = {index};
        uint64_t cookie, length;
        result = snd_client_send(&client, SND_PCM_INFO, arguments, 0, 0, 0, 0,
                                 &cookie);
        if (result != AETHER_OK)
            break;
        aether_handle_t memory = 0;
        uint64_t deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                            UINT64_C(5000000000);
        result = snd_client_receive_object(&client, &response, &cookie, &memory,
                                           &length, deadline);
        if (result != AETHER_OK)
            break;
        if (memory == 0 || length < sizeof(info)) {
            if (memory)
                (void)aether_destroy_handle(memory);
            result = AETHER_FAULT;
            break;
        }
        int64_t mapped =
            aether_map_any(0, memory, 0, AETHER_PAGE_SIZE, AETHER_PROT_READ);
        if (mapped < 0) {
            (void)aether_destroy_handle(memory);
            result = (int)mapped;
            break;
        }
        memcpy(&info, (const void *)(uintptr_t)mapped, sizeof(info));
        (void)aether_unmap(0, (uint64_t)mapped, AETHER_PAGE_SIZE);
        (void)aether_destroy_handle(memory);
        if (response.status != AETHER_OK ||
            response.operation != SND_PCM_INFO) {
            result = AETHER_FAULT;
            break;
        }
        if (info.direction == SND_PLAYBACK && info.channels_max >= 2 &&
            (info.formats & (UINT64_C(1) << SND_S16)) &&
            (info.rates & (UINT64_C(1) << 7))) {
            stream = index;
            break;
        }
    }
    if (result == AETHER_OK && stream == stream_count)
        result = AETHER_NOT_SUPPORTED;
    struct snd_config config = {.stream = stream,
                                .buffer_bytes = 4096,
                                .period_bytes = 1024,
                                .rate = 48000,
                                .channels = 2,
                                .format = SND_S16};
    uint64_t arguments[SND_SLOTS] = {0};
    memcpy(arguments, &config, sizeof(config));
    if (result == AETHER_OK)
        result = snd_client_call(&client, SND_CONFIGURE, arguments, &response);
    arguments[0] = stream;
    if (result == AETHER_OK)
        result = snd_client_call(&client, SND_PREPARE, arguments, &response);
    if (result == AETHER_OK)
        result = snd_client_call(&client, SND_START, arguments, &response);
    int64_t made =
        aether_memory_create(4096, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (result == AETHER_OK && made < 0)
        result = (int)made;
    aether_handle_t memory = made > 0 ? (aether_handle_t)made : 0;
    int64_t mapped = memory
                         ? aether_map_any(0, memory, 0, 4096,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE)
                         : AETHER_NO_MEMORY;
    if (result == AETHER_OK && mapped < 0)
        result = (int)mapped;
    if (result == AETHER_OK) {
        int16_t *samples = (int16_t *)(uintptr_t)mapped;
        for (size_t frame = 0; frame < 256; ++frame) {
            int16_t sample = frame & 16U ? 5000 : -5000;
            samples[frame * 2] = sample;
            samples[frame * 2 + 1] = sample;
        }
        for (size_t period = 0; period < 4 && result == AETHER_OK; ++period) {
            uint64_t transfer_args[SND_SLOTS] = {stream};
            uint64_t cookie;
            result = snd_client_send(
                &client, SND_TRANSFER, transfer_args, memory,
                AETHER_RIGHT_READ | AETHER_RIGHT_MAP, 0, 1024, &cookie);
            if (result == AETHER_OK) {
                result = snd_client_receive(
                    &client, &response, &cookie,
                    (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                        UINT64_C(5000000000));
                if (result == AETHER_OK &&
                    (response.operation != SND_TRANSFER ||
                     response.arguments[0] != 1024))
                    result = AETHER_FAULT;
            }
        }
    }
    if (mapped >= 0)
        (void)aether_unmap(0, (uint64_t)mapped, 4096);
    if (memory)
        (void)aether_destroy_handle(memory);
    arguments[0] = stream;
    if (stream < stream_count) {
        if (result == AETHER_OK)
            result = snd_client_call(&client, SND_STOP, arguments, &response);
        int released =
            snd_client_call(&client, SND_RELEASE, arguments, &response);
        if (result == AETHER_OK)
            result = released;
    }
    snd_client_close(&client);
    if (result == AETHER_OK) {
        static const char message[] =
            "sound: PCM protocol playback transfers passed";
        (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1);
    }
    return result;
}
