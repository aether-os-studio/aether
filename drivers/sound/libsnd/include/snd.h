#ifndef AETHER_SND_H
#define AETHER_SND_H

#include <aether/ipc.h>
#include <stdbool.h>

/* Versioned, capability-based sound protocol. Channel tags identify sessions;
 * cookies identify requests, including transfers completed out of order.
 * No pointers or Linux ioctl structures cross the driver boundary. */
#define SND_VERSION UINT32_C(0x534e0001)
#define SND_SLOTS 6U
#define SND_PREFIX "sound/"

enum snd_operation {
    SND_CONNECT = 1, /* Carry reply channel; reply carries session channel. */
    SND_CARD_INFO,   /* Reply: stream, jack, channel-map counts. */
    SND_PCM_INFO,    /* arg[0]: stream; reply: struct aether_snd_pcm_info. */
    SND_JACK_INFO,   /* arg[0]: jack; reply: struct snd_jack_info. */
    SND_CHMAP_INFO,  /* arg[0]: map; memory: struct snd_chmap_info. */
    SND_CONFIGURE,   /* args: struct snd_config. Claims stream for session. */
    SND_PREPARE,     /* arg[0]: stream; resets position and recovers XRUN. */
    SND_START,
    SND_STOP,     /* Discard queued audio, reset position, return to SETUP. */
    SND_RELEASE,  /* STOP then RELEASE returns all queued transfers. */
    SND_TRANSFER, /* arg[0]: stream. Memory offset/length: PCM bytes.
                   * Reply only when hardware completes; args: bytes, latency.
                   */
    SND_STATUS,   /* arg[0]: stream; reply: state, completed bytes, latency. */
    SND_CLOSE,
    SND_ENQUEUE, /* Playback only: copy into device queue and acknowledge.
                  * Valid in PREPARED or RUNNING; bounded by buffer_bytes.
                  * STATUS reports hardware completion and queued latency.
                  */
};

enum snd_direction { SND_PLAYBACK, SND_CAPTURE };
enum snd_state { SND_OPEN, SND_SETUP, SND_PREPARED, SND_RUNNING, SND_XRUN };

/* Sample encodings are little endian, packed unless their name ends in _32.
 * The bitmaps below use these stable protocol identifiers. */
enum snd_format {
    SND_IMA_ADPCM,
    SND_MU_LAW,
    SND_A_LAW,
    SND_S8,
    SND_U8,
    SND_S16,
    SND_U16,
    SND_S18_3,
    SND_U18_3,
    SND_S20_3,
    SND_U20_3,
    SND_S24_3,
    SND_U24_3,
    SND_S20_32,
    SND_U20_32,
    SND_S24_32,
    SND_U24_32,
    SND_S32,
    SND_U32,
    SND_FLOAT,
    SND_FLOAT64,
    SND_DSD_U8,
    SND_DSD_U16,
    SND_DSD_U32,
    SND_IEC958_SUBFRAME,
};

struct aether_snd_pcm_info {
    uint32_t node, features;
    uint64_t formats, rates; /* rates: bit indexes in snd_rates[]. */
    uint8_t direction, channels_min, channels_max, reserved[5];
};

struct snd_jack_info {
    uint32_t node, features, configuration, capabilities;
    uint8_t connected, reserved[7];
};

/* Channel positions use the virtio sound specification's channel positions. */
struct snd_chmap_info {
    uint32_t node;
    uint8_t direction, channels, positions[18];
};

struct snd_config {
    uint32_t stream, buffer_bytes, period_bytes, rate;
    uint32_t channels, format;
};

struct snd_control {
    uint32_t version, operation;
    int32_t status;
    uint32_t flags;
    uint64_t arguments[SND_SLOTS];
};

_Static_assert(sizeof(struct snd_control) == AETHER_IPC_CONTROL_SIZE,
               "sound control ABI");
_Static_assert(sizeof(struct aether_snd_pcm_info) == 32, "sound PCM ABI");
_Static_assert(sizeof(struct snd_config) <= SND_SLOTS * sizeof(uint64_t),
               "sound configuration ABI");

extern const uint32_t snd_rates[14];
unsigned int snd_format_bits(uint32_t format);
int snd_config_validate(const struct aether_snd_pcm_info *info,
                        const struct snd_config *config);
int snd_decode(const struct aether_completion *completion,
               struct snd_control *control);
int snd_send(aether_handle_t channel, const struct snd_control *control,
             aether_handle_t memory, uint32_t rights, uint64_t offset,
             uint64_t length, uint64_t cookie);

/* A client owns its reply queue and closes every transferred capability.
 * Multiple outstanding transfers are supported; serialize calls per client. */
struct snd_client {
    aether_handle_t queue, session;
    const struct aether_queue_header *mapping;
    uint64_t next_cookie;
};

int snd_client_open(struct snd_client *client, aether_handle_t endpoint);
void snd_client_close(struct snd_client *client);
int snd_client_pcm_info(struct snd_client *client, uint32_t stream,
                        struct aether_snd_pcm_info *info);
int snd_client_send(struct snd_client *client, uint32_t operation,
                    const uint64_t *arguments, aether_handle_t memory,
                    uint32_t rights, uint64_t offset, uint64_t length,
                    uint64_t *cookie);
int snd_client_receive(struct snd_client *client, struct snd_control *control,
                       uint64_t *cookie, uint64_t deadline);
int snd_client_receive_object(struct snd_client *client,
                              struct snd_control *control, uint64_t *cookie,
                              aether_handle_t *memory, uint64_t *length,
                              uint64_t deadline);
int snd_client_call(struct snd_client *client, uint32_t operation,
                    const uint64_t *arguments, struct snd_control *reply);

#endif
