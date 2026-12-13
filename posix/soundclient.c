#include "soundclient.h"

#include "nodes.h"

#include <aether/ambus.h>
#include <aether/format.h>
#include <aether/lock.h>
#include <aether/posix.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <snd.h>
#include <stddef.h>
#include <linux/types.h>
#include <linux/posix_types.h>
#include <sys/ioctl.h>
/* ALSA's UAPI includes libc's allocation header although its declarations
 * need only the standard size types already included above. */
#define _STDLIB_H 1
#define __linux__ 1
#include <sound/asound.h>
#undef __linux__
#undef _STDLIB_H

#define SOUND_PREFIX "sound/"
#define SOUND_REPLY_QUEUE 32U
#define SOUND_ANSWERS_PER_PASS 16U
#define SOUND_RETRY_NS UINT64_C(1000000000)
#define SOUND_ANSWER_NS UINT64_C(5000000000)
#define SOUND_ENUMERATE_COOKIE UINT64_C(1)

struct sound_card {
    struct sound_card *next;
    char name[AMBUS_NAME_SIZE];
    uint32_t number;
    aether_handle_t endpoint;
    struct aether_snd_pcm_info *streams;
    size_t stream_count;
    size_t references;
    bool removed;
    bool seen;
};

struct sound_open {
    struct sound_open *next;
    struct ulock lock;
    uint64_t description;
    uint64_t device;
    struct sound_card *card;
    struct snd_client client;
    struct aether_snd_pcm_info *pcm;
    uint32_t stream;
    struct snd_config configuration;
    uint64_t completed;
    snd_pcm_uframes_t start_threshold;
    snd_pcm_uframes_t avail_min;
    snd_pcm_uframes_t boundary;
    bool configured, prepared, running;
};

static aether_handle_t bus, queue, reply_channel;
static const struct aether_queue_header *mapping;
static struct sound_card *cards;
static struct sound_open *opens;
static struct ulock cards_lock = ULOCK_INITIALIZER;
static struct ulock opens_lock = ULOCK_INITIALIZER;
static uint32_t page_size;
static char cursor[AMBUS_NAME_SIZE];
static uint64_t deadline, next_scan;
static bool watching, dirty = true, enumerating;

static struct sound_card *card_numbered(uint32_t number) {
    for (struct sound_card *card = cards; card != NULL; card = card->next)
        if (card->number == number)
            return card;
    return NULL;
}

static struct sound_card *card_for_device(uint64_t device,
                                          struct aether_snd_pcm_info **pcm) {
    uint32_t minor = AETHER_DEVICE_MINOR(device);
    uint32_t number = minor / 32U;
    struct sound_card *card = card_numbered(number);
    if (card == NULL)
        return NULL;
    if (pcm != NULL) {
        *pcm = NULL;
        uint32_t local = minor % 32U;
        if (local < 16U)
            return local == 0 ? card : NULL;
        uint32_t node = (local - 16U) / 8U;
        uint32_t direction = local % 8U >= 4U ? SND_CAPTURE : SND_PLAYBACK;
        for (size_t index = 0; index < card->stream_count; ++index)
            if (card->streams[index].node == node &&
                card->streams[index].direction == direction) {
                *pcm = &card->streams[index];
                return card;
            }
        return NULL;
    }
    return card;
}

static uint64_t minor_of(uint32_t card, uint32_t node, uint32_t direction) {
    return (uint64_t)card * 32U + 16U + (uint64_t)node * 8U +
           (direction == SND_CAPTURE ? 4U : 0U);
}

static int publish_node(const char *name, uint32_t minor) {
    struct posix_device device = {.mode = 0020660U,
                                  .gid = 29,
                                  .device =
                                      AETHER_DEVICE(AETHER_MAJOR_SOUND, minor),
                                  .subsystem = "sound"};
    size_t length = strnlen(name, sizeof(device.name));
    if (length == 0 || length >= sizeof(device.name))
        return AETHER_INVALID;
    memcpy(device.name, name, length + 1U);
    return posix_nodes_devtmpfs_publish(&device);
}

static void unpublish_card(const struct sound_card *card) {
    char name[AETHER_POSIX_NAME_MAX];
    (void)usnprintf(name, sizeof(name), "snd/controlC%u", card->number);
    posix_nodes_devtmpfs_unpublish(name);
    for (size_t index = 0; index < card->stream_count; ++index) {
        const struct aether_snd_pcm_info *stream = &card->streams[index];
        (void)usnprintf(name, sizeof(name), "snd/pcmC%uD%up", card->number,
                        stream->node);
        posix_nodes_devtmpfs_unpublish(name);
        (void)usnprintf(name, sizeof(name), "snd/pcmC%uD%uc", card->number,
                        stream->node);
        posix_nodes_devtmpfs_unpublish(name);
    }
}

static void card_free(struct sound_card *card) {
    unpublish_card(card);
    if (card->endpoint != 0)
        (void)aether_destroy_handle(card->endpoint);
    ufree(card->streams);
    ufree(card);
}

static struct sound_card *card_named(const char *name) {
    for (struct sound_card *card = cards; card != NULL; card = card->next)
        if (memcmp(card->name, name, sizeof(card->name)) == 0)
            return card;
    return NULL;
}

static uint32_t card_number(void) {
    uint32_t number = 0;
    for (;;) {
        bool used = false;
        for (struct sound_card *card = cards; card != NULL; card = card->next)
            if (card->number == number) {
                used = true;
                break;
            }
        if (!used)
            return number;
        if (number == UINT32_MAX / 32U)
            return UINT32_MAX;
        ++number;
    }
}

static int pcm_info(struct snd_client *client, uint32_t index,
                    struct aether_snd_pcm_info *info) {
    struct snd_control control;
    uint64_t arguments[SND_SLOTS] = {index};
    uint64_t cookie = 0, length = 0;
    int result =
        snd_client_send(client, SND_PCM_INFO, arguments, 0, 0, 0, 0, &cookie);
    if (result != AETHER_OK)
        return result;
    aether_handle_t memory = 0;
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    uint64_t timeout = now < 0 || (uint64_t)now > UINT64_MAX - SOUND_ANSWER_NS
                           ? AETHER_WAIT_FOREVER
                           : (uint64_t)now + SOUND_ANSWER_NS;
    result = snd_client_receive_object(client, &control, &cookie, &memory,
                                       &length, timeout);
    if (result == AETHER_OK &&
        (control.operation != SND_PCM_INFO || control.status != AETHER_OK ||
         memory == 0 || length < sizeof(*info)))
        result = AETHER_FAULT;
    if (result == AETHER_OK) {
        int64_t address =
            aether_map_any(0, memory, 0, page_size, AETHER_PROT_READ);
        if (address < 0)
            result = (int)address;
        else {
            memcpy(info, (const void *)(uintptr_t)address, sizeof(*info));
            (void)aether_unmap(0, (uint64_t)address, page_size);
        }
    }
    if (memory != 0)
        (void)aether_destroy_handle(memory);
    return result;
}

static int card_open(struct sound_card *card, aether_handle_t endpoint) {
    struct snd_client client;
    int result = snd_client_open(&client, endpoint);
    if (result != AETHER_OK)
        return result;
    struct snd_control control;
    result = snd_client_call(&client, SND_CARD_INFO, NULL, &control);
    if (result == AETHER_OK && control.operation != SND_CARD_INFO)
        result = AETHER_FAULT;
    uint64_t count = result == AETHER_OK ? control.arguments[0] : 0;
    if (result == AETHER_OK && count > SIZE_MAX / sizeof(*card->streams))
        result = AETHER_LIMIT;
    if (result == AETHER_OK && count != 0) {
        card->streams = ucalloc((size_t)count, sizeof(*card->streams));
        if (card->streams == NULL)
            result = AETHER_NO_MEMORY;
    }
    for (size_t index = 0; result == AETHER_OK && index < count; ++index) {
        result = pcm_info(&client, (uint32_t)index, &card->streams[index]);
        if (result == AETHER_OK)
            ++card->stream_count;
    }
    snd_client_close(&client);
    if (result != AETHER_OK)
        return result;
    card->endpoint = endpoint;
    card->number = card_number();
    if (card->number == UINT32_MAX)
        return AETHER_LIMIT;
    char name[AETHER_POSIX_NAME_MAX];
    int length;
    for (size_t index = 0; result == AETHER_OK && index < card->stream_count;
         ++index) {
        const struct aether_snd_pcm_info *stream = &card->streams[index];
        if (stream->direction != SND_PLAYBACK &&
            stream->direction != SND_CAPTURE) {
            result = AETHER_INVALID;
            break;
        }
        const char suffix = stream->direction == SND_PLAYBACK ? 'p' : 'c';
        length = usnprintf(name, sizeof(name), "snd/pcmC%uD%u%c", card->number,
                           stream->node, suffix);
        if (length < 0 || (size_t)length >= sizeof(name)) {
            result = AETHER_LIMIT;
            break;
        }
        uint64_t minor =
            minor_of(card->number, stream->node, stream->direction);
        result = minor > UINT32_MAX ? AETHER_LIMIT
                                    : publish_node(name, (uint32_t)minor);
    }
    /* ALSA publishes control last. Its udev rule triggers the parent card's
     * change event only after every PCM node exists. */
    if (result == AETHER_OK) {
        length = usnprintf(name, sizeof(name), "snd/controlC%u", card->number);
        result = length < 0 || (size_t)length >= sizeof(name)
                     ? AETHER_LIMIT
                     : publish_node(name, card->number * 32U);
    }
    if (result != AETHER_OK)
        unpublish_card(card);
    return result;
}

static bool open_ends(void) {
    if (mapping != NULL)
        return true;
    int64_t created = aether_queue_create(SOUND_REPLY_QUEUE);
    if (created < 0)
        return false;
    queue = (aether_handle_t)created;
    int64_t address = aether_queue_map(queue, 0, 0);
    if (address < 0) {
        (void)aether_destroy_handle(queue);
        queue = 0;
        return false;
    }
    mapping = (const struct aether_queue_header *)(uintptr_t)address;
    created = aether_channel_create(queue);
    if (created < 0) {
        (void)aether_unmap(0, (uint64_t)address, mapping->mapping_size);
        mapping = NULL;
        (void)aether_destroy_handle(queue);
        queue = 0;
        return false;
    }
    reply_channel = (aether_handle_t)created;
    return true;
}

int posix_soundclient_start(aether_handle_t bus_handle, uint32_t page) {
    bus = bus_handle;
    page_size = page;
    if (bus_handle == 0 || page == 0 || !open_ends())
        return AETHER_OK;
    if (!watching &&
        ambus_watch(bus_handle, reply_channel, SOUND_PREFIX, 0) == AETHER_OK)
        watching = true;
    return AETHER_OK;
}

bool posix_soundclient_watching(void) { return mapping != NULL; }

void posix_soundclient_observe(struct aether_queue_wait *wait) {
    wait->queue = queue;
    wait->sequence = aether_queue_sequence(mapping);
}

static void finish_scan_locked(uint64_t now) {
    struct sound_card **link = &cards;
    while (*link != NULL) {
        struct sound_card *card = *link;
        if (!card->seen) {
            *link = card->next;
            card->removed = true;
            unpublish_card(card);
            if (card->references == 0)
                card_free(card);
        } else
            link = &card->next;
    }
    cursor[0] = 0;
    enumerating = false;
    next_scan = now + SOUND_RETRY_NS;
}

static void finish_scan(uint64_t now) {
    ulock_lock(&cards_lock);
    finish_scan_locked(now);
    ulock_unlock(&cards_lock);
}

static void enumerate_next(uint64_t now) {
    if (ambus_enumerate(bus, reply_channel, SOUND_PREFIX,
                        cursor[0] != 0 ? cursor : NULL,
                        SOUND_ENUMERATE_COOKIE) != AETHER_OK) {
        enumerating = false;
        dirty = true;
        next_scan = now + SOUND_RETRY_NS;
        return;
    }
    enumerating = true;
    deadline = now + SOUND_ANSWER_NS;
}

bool posix_soundclient_poll(aether_handle_t bus_handle, uint64_t now) {
    if (mapping == NULL || page_size == 0)
        return false;
    bus = bus_handle;
    if (!watching &&
        ambus_watch(bus, reply_channel, SOUND_PREFIX, 0) == AETHER_OK)
        watching = true;
    if (enumerating && now >= deadline) {
        enumerating = false;
        dirty = true;
    }
    if (!enumerating && dirty && now >= next_scan) {
        dirty = false;
        cursor[0] = 0;
        for (struct sound_card *card = cards; card != NULL; card = card->next)
            card->seen = false;
        enumerate_next(now);
    }
    bool work = false;
    for (size_t pass = 0; pass < SOUND_ANSWERS_PER_PASS; ++pass) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        if (aether_queue_receive(queue, mapping, &completion, &capability) !=
            AETHER_OK)
            break;
        work = true;
        struct ambus_control control;
        if (ambus_decode(&completion, &control) != AETHER_OK) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        if (control.operation == AMBUS_NOTICE && completion.cookie == 0) {
            dirty = true;
            next_scan = now;
            continue;
        }
        if (control.operation != AMBUS_ENUMERATE ||
            completion.cookie != SOUND_ENUMERATE_COOKIE || !enumerating) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        if (control.status != AETHER_OK || capability == 0 ||
            completion.flags != AETHER_COMPLETION_CHANNEL) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            finish_scan(now);
            continue;
        }
        memcpy(cursor, control.name, sizeof(cursor));
        cursor[sizeof(cursor) - 1U] = 0;
        ulock_lock(&cards_lock);
        struct sound_card *card = card_named(cursor);
        if (card != NULL) {
            card->seen = true;
            (void)aether_destroy_handle(capability);
        } else {
            card = ucalloc(1, sizeof(*card));
            if (card == NULL) {
                (void)aether_destroy_handle(capability);
                dirty = true;
                finish_scan_locked(now);
                continue;
            }
            memcpy(card->name, cursor, sizeof(card->name));
            int result = card_open(card, capability);
            if (result == AETHER_OK) {
                card->seen = true;
                card->next = cards;
                cards = card;
            } else {
                (void)aether_destroy_handle(capability);
                ufree(card->streams);
                ufree(card);
            }
        }
        ulock_unlock(&cards_lock);
        enumerate_next(now);
    }
    return work;
}

bool posix_soundclient_owns(uint64_t device) {
    return AETHER_DEVICE_MAJOR(device) == AETHER_MAJOR_SOUND;
}

static struct sound_open *open_for(uint64_t device, uint64_t identifier) {
    ulock_lock(&opens_lock);
    for (struct sound_open *open = opens; open != NULL; open = open->next)
        if (open->description == identifier) {
            ulock_unlock(&opens_lock);
            return open;
        }
    struct aether_snd_pcm_info *pcm = NULL;
    ulock_lock(&cards_lock);
    struct sound_card *card = card_for_device(device, &pcm);
    struct sound_open *open = card == NULL ? NULL : ucalloc(1, sizeof(*open));
    int result = open == NULL ? AETHER_POSIX_NO_DEVICE
                              : snd_client_open(&open->client, card->endpoint);
    if (result == AETHER_OK)
        ++card->references;
    ulock_unlock(&cards_lock);
    if (result != AETHER_OK) {
        ufree(open);
        ulock_unlock(&opens_lock);
        return NULL;
    }
    ulock_init(&open->lock);
    open->description = identifier;
    open->device = device;
    open->card = card;
    open->pcm = pcm;
    if (pcm != NULL)
        open->stream = (uint32_t)(pcm - card->streams);
    open->next = opens;
    opens = open;
    ulock_unlock(&opens_lock);
    return open;
}

static int snd_call(struct sound_open *open, uint32_t operation,
                    const uint64_t *arguments, struct snd_control *reply) {
    int result = snd_client_call(&open->client, operation, arguments, reply);
    if (result == AETHER_OK && reply->operation != operation)
        return AETHER_FAULT;
    return result;
}

void posix_soundclient_close(uint64_t description) {
    ulock_lock(&opens_lock);
    struct sound_open **link = &opens;
    while (*link != NULL && (*link)->description != description)
        link = &(*link)->next;
    struct sound_open *open = *link;
    if (open != NULL)
        *link = open->next;
    ulock_unlock(&opens_lock);
    if (open == NULL)
        return;
    ulock_lock(&open->lock);
    if (open->pcm != NULL) {
        uint64_t arguments[SND_SLOTS] = {open->stream};
        struct snd_control reply;
        if (open->running)
            (void)snd_call(open, SND_STOP, arguments, &reply);
        if (open->configured)
            (void)snd_call(open, SND_RELEASE, arguments, &reply);
    }
    snd_client_close(&open->client);
    ulock_unlock(&open->lock);
    ulock_lock(&cards_lock);
    if (--open->card->references == 0 && open->card->removed)
        card_free(open->card);
    ulock_unlock(&cards_lock);
    ufree(open);
}

static bool format_number(uint32_t format, uint32_t *alsa) {
    switch (format) {
    case SND_U8:
        *alsa = SNDRV_PCM_FORMAT_U8;
        return true;
    case SND_S16:
        *alsa = SNDRV_PCM_FORMAT_S16_LE;
        return true;
    case SND_U16:
        *alsa = SNDRV_PCM_FORMAT_U16_LE;
        return true;
    case SND_S24_3:
        *alsa = SNDRV_PCM_FORMAT_S24_3LE;
        return true;
    case SND_U24_3:
        *alsa = SNDRV_PCM_FORMAT_U24_3LE;
        return true;
    case SND_S32:
        *alsa = SNDRV_PCM_FORMAT_S32_LE;
        return true;
    case SND_U32:
        *alsa = SNDRV_PCM_FORMAT_U32_LE;
        return true;
    default:
        return false;
    }
}

static bool format_index(uint32_t alsa, uint32_t *format) {
    for (uint32_t candidate = 0; candidate < 64; ++candidate) {
        uint32_t mapped;
        if (format_number(candidate, &mapped) && mapped == alsa) {
            *format = candidate;
            return true;
        }
    }
    return false;
}

static void pcm_info_fill(const struct sound_card *card,
                          const struct aether_snd_pcm_info *source,
                          struct snd_pcm_info *info) {
    memset(info, 0, sizeof(*info));
    info->device = source->node;
    info->subdevice = 0;
    info->stream = source->direction == SND_CAPTURE ? SNDRV_PCM_STREAM_CAPTURE
                                                    : SNDRV_PCM_STREAM_PLAYBACK;
    info->card = (int)card->number;
    memcpy(info->id, "Aether", sizeof("Aether"));
    memcpy(info->name, "Aether PCM", sizeof("Aether PCM"));
    memcpy(info->subname, "Aether PCM", sizeof("Aether PCM"));
    info->dev_class = SNDRV_PCM_CLASS_GENERIC;
    info->subdevices_count = 1;
    info->subdevices_avail = 1;
}

static int pcm_map(const struct aether_snd_pcm_info *pcm, uint64_t *formats,
                   uint32_t *rates, uint32_t *rate_min, uint32_t *rate_max) {
    *formats = 0;
    *rates = 0;
    *rate_min = UINT32_MAX;
    *rate_max = 0;
    for (uint32_t index = 0; index < 64; ++index) {
        uint32_t alsa;
        if ((pcm->formats & (UINT64_C(1) << index)) != 0 &&
            format_number(index, &alsa) && alsa < 64)
            *formats |= UINT64_C(1) << alsa;
    }
    for (uint32_t index = 0; index < 64 && index < 32; ++index)
        if ((pcm->rates & (UINT64_C(1) << index)) != 0 && index < 14) {
            uint32_t rate = snd_rates[index];
            if (rate < *rate_min)
                *rate_min = rate;
            if (rate > *rate_max)
                *rate_max = rate;
            *rates |= UINT32_C(1) << index;
        }
    return *formats != 0 && *rates != 0 ? AETHER_OK : AETHER_NOT_SUPPORTED;
}

static void pcm_mask_filter(struct snd_mask *mask, uint64_t supported) {
    for (uint32_t word = 0; word < sizeof(mask->bits) / sizeof(mask->bits[0]);
         ++word) {
        uint32_t allowed = word < 2 ? (uint32_t)(supported >> (word * 32U)) : 0;
        uint32_t refined = mask->bits[word] & allowed;
        if (refined != mask->bits[word])
            mask->bits[word] = refined;
    }
}

static int pcm_interval_refine(struct snd_pcm_hw_params *params,
                               uint32_t parameter, uint32_t minimum,
                               uint32_t maximum) {
    struct snd_interval *interval =
        &params->intervals[parameter - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    if (interval->empty)
        return AETHER_INVALID;
    uint32_t old_min = interval->min, old_max = interval->max;
    if (interval->openmin || interval->min < minimum)
        interval->min = minimum;
    if (interval->openmax || interval->max > maximum)
        interval->max = maximum;
    interval->openmin = 0;
    interval->openmax = 0;
    interval->integer = 1;
    if (interval->min > interval->max)
        return AETHER_INVALID;
    if (old_min != interval->min || old_max != interval->max)
        params->cmask |= UINT32_C(1) << parameter;
    return AETHER_OK;
}

static int pcm_hw_refine(struct sound_open *open,
                         struct snd_pcm_hw_params *params) {
    if (open->pcm == NULL)
        return AETHER_INVALID;
    uint64_t formats;
    uint32_t rates, rate_min, rate_max;
    int result = pcm_map(open->pcm, &formats, &rates, &rate_min, &rate_max);
    if (result != AETHER_OK)
        return result;
    params->cmask = 0;
    pcm_mask_filter(&params->masks[SNDRV_PCM_HW_PARAM_ACCESS],
                    UINT32_C(1) << SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    pcm_mask_filter(&params->masks[SNDRV_PCM_HW_PARAM_FORMAT], formats);
    pcm_mask_filter(&params->masks[SNDRV_PCM_HW_PARAM_SUBFORMAT],
                    UINT32_C(1) << SNDRV_PCM_SUBFORMAT_STD);
    result =
        pcm_interval_refine(params, SNDRV_PCM_HW_PARAM_CHANNELS,
                            open->pcm->channels_min, open->pcm->channels_max);
    if (result == AETHER_OK)
        result = pcm_interval_refine(params, SNDRV_PCM_HW_PARAM_RATE, rate_min,
                                     rate_max);
    if (result == AETHER_OK)
        result =
            pcm_interval_refine(params, SNDRV_PCM_HW_PARAM_SAMPLE_BITS, 8, 32);
    if (result == AETHER_OK)
        result = pcm_interval_refine(params, SNDRV_PCM_HW_PARAM_FRAME_BITS,
                                     (uint32_t)open->pcm->channels_min * 8U,
                                     (uint32_t)open->pcm->channels_max * 32U);
    if (result == AETHER_OK)
        result = pcm_interval_refine(params, SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 1,
                                     UINT32_MAX);
    if (result == AETHER_OK)
        result = pcm_interval_refine(params, SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 2,
                                     UINT32_MAX);
    if (result == AETHER_OK)
        result = pcm_interval_refine(params, SNDRV_PCM_HW_PARAM_PERIODS, 2,
                                     UINT32_MAX);
    if (result == AETHER_OK)
        params->info =
            SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER;
    return result;
}

static uint32_t interval_exact(const struct snd_pcm_hw_params *params,
                               uint32_t parameter) {
    const struct snd_interval *interval =
        &params->intervals[parameter - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    return interval->min == interval->max && !interval->empty ? interval->min
                                                              : 0;
}

static int pcm_hw_params_apply(struct sound_open *open,
                               const struct snd_pcm_hw_params *params) {
    uint32_t alsa_format = UINT32_MAX;
    const struct snd_mask *mask =
        &params
             ->masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK];
    for (uint32_t index = 0; index < SNDRV_MASK_MAX; ++index)
        if ((mask->bits[index / 32U] & (UINT32_C(1) << (index % 32U))) != 0) {
            alsa_format = index;
            break;
        }
    uint32_t format = 0,
             channels = interval_exact(params, SNDRV_PCM_HW_PARAM_CHANNELS);
    uint32_t rate = interval_exact(params, SNDRV_PCM_HW_PARAM_RATE);
    uint32_t period_bytes =
        interval_exact(params, SNDRV_PCM_HW_PARAM_PERIOD_BYTES);
    uint32_t buffer_bytes =
        interval_exact(params, SNDRV_PCM_HW_PARAM_BUFFER_BYTES);
    if (alsa_format == UINT32_MAX || !format_index(alsa_format, &format) ||
        channels == 0 || rate == 0)
        return AETHER_INVALID;
    if (period_bytes == 0 || buffer_bytes == 0) {
        uint32_t period_frames =
            interval_exact(params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
        uint32_t buffer_frames =
            interval_exact(params, SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
        unsigned int bits = snd_format_bits(format);
        uint64_t frame_bytes = (uint64_t)bits * channels / 8U;
        if (period_bytes == 0 && period_frames != 0 && frame_bytes != 0 &&
            (uint64_t)period_frames * frame_bytes <= UINT32_MAX)
            period_bytes = (uint32_t)((uint64_t)period_frames * frame_bytes);
        if (buffer_bytes == 0 && buffer_frames != 0 && frame_bytes != 0 &&
            (uint64_t)buffer_frames * frame_bytes <= UINT32_MAX)
            buffer_bytes = (uint32_t)((uint64_t)buffer_frames * frame_bytes);
    }
    struct snd_config config = {.stream = open->stream,
                                .buffer_bytes = buffer_bytes,
                                .period_bytes = period_bytes,
                                .rate = rate,
                                .channels = channels,
                                .format = format};
    int result = snd_config_validate(open->pcm, &config);
    if (result != AETHER_OK)
        return result;
    uint64_t arguments[SND_SLOTS] = {0};
    memcpy(arguments, &config, sizeof(config));
    struct snd_control reply;
    result = snd_call(open, SND_CONFIGURE, arguments, &reply);
    if (result == AETHER_OK) {
        open->configuration = config;
        open->configured = true;
        open->prepared = false;
        open->running = false;
        open->completed = 0;
    }
    return result;
}

static int pcm_operation(struct sound_open *open, uint32_t operation) {
    if (open->pcm == NULL || !open->configured)
        return AETHER_INVALID;
    uint64_t arguments[SND_SLOTS] = {open->stream};
    struct snd_control reply;
    int result = snd_call(open, operation, arguments, &reply);
    if (result == AETHER_OK) {
        if (operation == SND_PREPARE) {
            open->prepared = true;
            open->running = false;
            open->completed = 0;
        } else if (operation == SND_START) {
            open->running = true;
        } else if (operation == SND_STOP) {
            open->running = open->prepared = false;
            open->completed = 0;
        } else if (operation == SND_RELEASE) {
            open->running = open->prepared = open->configured = false;
        }
    }
    return result;
}

static int pcm_transfer(struct sound_open *open, aether_handle_t memory,
                        uint64_t offset, size_t length, size_t *actual,
                        bool nonblocking) {
    if (open->pcm == NULL || !open->configured)
        return AETHER_NOT_SUPPORTED;
    bool capture = open->pcm->direction == SND_CAPTURE;
    if (!open->running && capture) {
        int result = pcm_operation(open, SND_START);
        if (result != AETHER_OK)
            return result;
    }
    uint64_t arguments[SND_SLOTS] = {open->stream};
    uint64_t cookie = 0;
    uint32_t operation = capture ? SND_TRANSFER : SND_ENQUEUE;
    int result;
    int64_t begin = aether_clock(AETHER_CLOCK_MONOTONIC);
    uint64_t retry_deadline =
        begin < 0 ? AETHER_WAIT_FOREVER : (uint64_t)begin + SOUND_ANSWER_NS;
    if (!capture && length > open->configuration.buffer_bytes)
        length = open->configuration.buffer_bytes;
retry:
    result = snd_client_send(&open->client, operation, arguments, memory,
                             capture ? AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP
                                     : AETHER_RIGHT_READ | AETHER_RIGHT_MAP,
                             offset, length, &cookie);
    if (result != AETHER_OK)
        return result;
    struct snd_control reply;
    aether_handle_t returned = 0;
    uint64_t received = 0;
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    uint64_t timeout = now < 0 || (uint64_t)now > UINT64_MAX - SOUND_ANSWER_NS
                           ? AETHER_WAIT_FOREVER
                           : (uint64_t)now + SOUND_ANSWER_NS;
    result = snd_client_receive_object(&open->client, &reply, &cookie,
                                       &returned, &received, timeout);
    if (returned != 0)
        (void)aether_destroy_handle(returned);
    if (result != AETHER_OK)
        return result;
    if (!capture && reply.operation == operation &&
        reply.status == AETHER_BUSY) {
        if (nonblocking || !open->running)
            return AETHER_POSIX_WOULD_BLOCK;
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= retry_deadline)
            return AETHER_TIMED_OUT;
        (void)aether_yield();
        goto retry;
    }
    if (reply.operation != operation || reply.status != AETHER_OK ||
        reply.arguments[0] > length)
        return reply.status != AETHER_OK ? (int)reply.status : AETHER_FAULT;
    *actual = (size_t)reply.arguments[0];
    open->completed += *actual;
    uint64_t frame_bytes = snd_format_bits(open->configuration.format) *
                           open->configuration.channels / 8U;
    if (!capture && !open->running && frame_bytes != 0 &&
        open->completed / frame_bytes >= open->start_threshold)
        return pcm_operation(open, SND_START);
    return AETHER_OK;
}

static int pcm_status(struct sound_open *open, struct snd_pcm_status *status) {
    memset(status, 0, sizeof(*status));
    if (!open->configured) {
        status->state = SNDRV_PCM_STATE_OPEN;
        return AETHER_OK;
    }
    uint64_t arguments[SND_SLOTS] = {open->stream};
    struct snd_control reply;
    int result = snd_call(open, SND_STATUS, arguments, &reply);
    if (result != AETHER_OK)
        return result;
    memset(status, 0, sizeof(*status));
    switch (reply.arguments[0]) {
    case SND_OPEN:
        status->state = SNDRV_PCM_STATE_OPEN;
        break;
    case SND_SETUP:
        status->state = SNDRV_PCM_STATE_SETUP;
        break;
    case SND_PREPARED:
        status->state = SNDRV_PCM_STATE_PREPARED;
        break;
    case SND_RUNNING:
        status->state = SNDRV_PCM_STATE_RUNNING;
        break;
    case SND_XRUN:
        status->state = SNDRV_PCM_STATE_XRUN;
        break;
    default:
        return AETHER_FAULT;
    }
    unsigned int frame_bits = snd_format_bits(open->configuration.format) *
                              open->configuration.channels;
    uint64_t frame_bytes = frame_bits / 8U;
    uint64_t buffer_frames =
        frame_bytes != 0 ? open->configuration.buffer_bytes / frame_bytes : 0;
    status->appl_ptr = open->completed / (frame_bytes == 0 ? 1 : frame_bytes);
    status->hw_ptr = reply.arguments[1] / (frame_bytes == 0 ? 1 : frame_bytes);
    if (open->boundary != 0) {
        status->appl_ptr %= open->boundary;
        status->hw_ptr %= open->boundary;
    }
    uint64_t submitted = open->completed / (frame_bytes == 0 ? 1 : frame_bytes);
    uint64_t finished =
        reply.arguments[1] / (frame_bytes == 0 ? 1 : frame_bytes);
    uint64_t queued = submitted >= finished ? submitted - finished : 0;
    status->delay = (snd_pcm_sframes_t)queued;
    status->avail = queued < buffer_frames ? buffer_frames - queued : 0;
    status->avail_max = status->avail;
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now >= 0) {
        status->tstamp.tv_sec = now / 1000000000;
        status->tstamp.tv_nsec = now % 1000000000;
    }
    return AETHER_OK;
}

static int card_ioctl(struct sound_open *open, uint64_t request, void *bytes,
                      size_t count, size_t *actual) {
    struct sound_card *card;
    ulock_lock(&cards_lock);
    card = card_for_device(open->device, NULL);
    uint32_t card_id = card != NULL ? card->number : UINT32_MAX;
    ulock_unlock(&cards_lock);
    if (card_id == UINT32_MAX)
        return AETHER_POSIX_NO_DEVICE;
    if (request == SNDRV_CTL_IOCTL_PVERSION) {
        if (count != sizeof(int))
            return AETHER_INVALID;
        *(int *)bytes = SNDRV_CTL_VERSION;
        *actual = count;
        return AETHER_OK;
    }
    if (request == SNDRV_CTL_IOCTL_CARD_INFO) {
        if (count != sizeof(struct snd_ctl_card_info))
            return AETHER_INVALID;
        struct snd_ctl_card_info *info = bytes;
        memset(info, 0, sizeof(*info));
        info->card = (int)card_id;
        memcpy(info->id, "AETHER", sizeof("AETHER"));
        memcpy(info->driver, "aether", sizeof("aether"));
        memcpy(info->name, "Aether sound", sizeof("Aether sound"));
        memcpy(info->longname, "Aether sound device",
               sizeof("Aether sound device"));
        *actual = count;
        return AETHER_OK;
    }
    if (request == SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE) {
        if (count != sizeof(int))
            return AETHER_INVALID;
        int *device = bytes;
        int previous = *device;
        int next = -1;
        ulock_lock(&cards_lock);
        card = card_numbered(card_id);
        if (card != NULL) {
            for (size_t index = 0; index < card->stream_count; ++index) {
                if ((int)card->streams[index].node > previous &&
                    (next < 0 || card->streams[index].node < (uint32_t)next))
                    next = (int)card->streams[index].node;
            }
        }
        ulock_unlock(&cards_lock);
        *device = next;
        *actual = count;
        return AETHER_OK;
    }
    if (request == SNDRV_CTL_IOCTL_PCM_INFO) {
        if (count != sizeof(struct snd_pcm_info))
            return AETHER_INVALID;
        struct snd_pcm_info *info = bytes;
        struct aether_snd_pcm_info source = {0};
        bool found = false;
        ulock_lock(&cards_lock);
        card = card_numbered(card_id);
        if (card != NULL)
            for (size_t index = 0; index < card->stream_count; ++index)
                if (card->streams[index].node == info->device &&
                    card->streams[index].direction ==
                        (info->stream == SNDRV_PCM_STREAM_CAPTURE
                             ? SND_CAPTURE
                             : SND_PLAYBACK)) {
                    source = card->streams[index];
                    found = true;
                    break;
                }
        if (found)
            pcm_info_fill(card, &source, info);
        ulock_unlock(&cards_lock);
        if (!found)
            return AETHER_POSIX_NO_DEVICE;
        *actual = count;
        return AETHER_OK;
    }
    if (request == SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS) {
        if (count != sizeof(int))
            return AETHER_INVALID;
        *actual = count;
        return AETHER_OK;
    }
    if (request == SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE) {
        if (count != sizeof(int) || *(int *)bytes < -1)
            return AETHER_INVALID;
        if (*(int *)bytes > 0)
            return AETHER_POSIX_NO_DEVICE;
        return AETHER_OK;
    }
    if (request == SNDRV_CTL_IOCTL_ELEM_LIST) {
        if (count != sizeof(struct snd_ctl_elem_list))
            return AETHER_INVALID;
        struct snd_ctl_elem_list *list = bytes;
        list->used = 0;
        list->count = 0;
        *actual = count;
        return AETHER_OK;
    }
    if (request == SNDRV_CTL_IOCTL_ELEM_INFO ||
        request == SNDRV_CTL_IOCTL_ELEM_READ ||
        request == SNDRV_CTL_IOCTL_ELEM_WRITE)
        return AETHER_NOT_FOUND;
    if (request == SNDRV_CTL_IOCTL_HWDEP_NEXT_DEVICE ||
        request == SNDRV_CTL_IOCTL_RAWMIDI_NEXT_DEVICE ||
        request == SNDRV_CTL_IOCTL_UMP_NEXT_DEVICE) {
        if (count != sizeof(int))
            return AETHER_INVALID;
        *(int *)bytes = -1;
        *actual = count;
        return AETHER_OK;
    }
    return AETHER_NOT_SUPPORTED;
}

int posix_soundclient_ioctl(uint64_t device, uint64_t identifier,
                            uint32_t flags, uint64_t request, void *bytes,
                            size_t count, aether_handle_t memory,
                            size_t *actual) {
    *actual = 0;
    if (!posix_soundclient_owns(device))
        return AETHER_POSIX_NO_DEVICE;
    struct sound_open *open = open_for(device, identifier);
    if (open == NULL)
        return AETHER_POSIX_NO_DEVICE;
    ulock_lock(&open->lock);
    int result;
    if (open->pcm == NULL)
        result = card_ioctl(open, request, bytes, count, actual);
    else if (request == SNDRV_PCM_IOCTL_PVERSION) {
        if (count != sizeof(int))
            result = AETHER_INVALID;
        else {
            *(int *)bytes = SNDRV_PCM_VERSION;
            *actual = count;
            result = AETHER_OK;
        }
    } else if (request == SNDRV_PCM_IOCTL_INFO) {
        if (count != sizeof(struct snd_pcm_info))
            result = AETHER_INVALID;
        else {
            struct snd_pcm_info info;
            ulock_lock(&cards_lock);
            struct sound_card *card = open->card;
            if (card != NULL)
                pcm_info_fill(card, open->pcm, &info);
            ulock_unlock(&cards_lock);
            if (card == NULL)
                result = AETHER_POSIX_NO_DEVICE;
            else {
                *(struct snd_pcm_info *)bytes = info;
                *actual = count;
                result = AETHER_OK;
            }
        }
    } else if (request == SNDRV_PCM_IOCTL_HW_REFINE) {
        result = count == sizeof(struct snd_pcm_hw_params)
                     ? pcm_hw_refine(open, bytes)
                     : AETHER_INVALID;
        if (result == AETHER_OK)
            *actual = count;
    } else if (request == SNDRV_PCM_IOCTL_HW_PARAMS) {
        result = count == sizeof(struct snd_pcm_hw_params)
                     ? pcm_hw_params_apply(open, bytes)
                     : AETHER_INVALID;
        if (result == AETHER_OK)
            *actual = count;
    } else if (request == SNDRV_PCM_IOCTL_SW_PARAMS) {
        if (count != sizeof(struct snd_pcm_sw_params))
            result = AETHER_INVALID;
        else {
            const struct snd_pcm_sw_params *params = bytes;
            open->start_threshold = params->start_threshold;
            open->avail_min = params->avail_min;
            open->boundary = params->boundary;
            *actual = count;
            result = AETHER_OK;
        }
    } else if (request == SNDRV_PCM_IOCTL_CHANNEL_INFO) {
        struct snd_pcm_channel_info *info = bytes;
        if (count != sizeof(*info) || !open->configured ||
            info->channel >= open->configuration.channels)
            result = AETHER_INVALID;
        else {
            unsigned int bits = snd_format_bits(open->configuration.format);
            info->offset = -1;
            info->first = info->channel * bits;
            info->step = open->configuration.channels * bits;
            *actual = count;
            result = AETHER_OK;
        }
    } else if (request == SNDRV_PCM_IOCTL_SYNC_PTR) {
        struct snd_pcm_sync_ptr *sync = bytes;
        struct snd_pcm_status status;
        result =
            count == sizeof(*sync) ? pcm_status(open, &status) : AETHER_INVALID;
        if (result == AETHER_OK) {
            if (!(sync->flags & SNDRV_PCM_SYNC_PTR_AVAIL_MIN))
                open->avail_min = sync->c.control.avail_min;
            memset(&sync->s, 0, sizeof(sync->s));
            sync->s.status.state = status.state;
            sync->s.status.hw_ptr = status.hw_ptr;
            sync->s.status.tstamp = status.tstamp;
            sync->c.control.appl_ptr = status.appl_ptr;
            sync->c.control.avail_min = open->avail_min;
            *actual = count;
        }
    } else if (request == SNDRV_PCM_IOCTL_WRITEI_FRAMES ||
               request == SNDRV_PCM_IOCTL_READI_FRAMES) {
        struct snd_xferi *transfer = bytes;
        size_t frame_bytes = snd_format_bits(open->configuration.format) *
                             open->configuration.channels / 8U;
        size_t amount = 0;
        bool capture = request == SNDRV_PCM_IOCTL_READI_FRAMES;
        if (count < sizeof(*transfer) || frame_bytes == 0 ||
            !open->configured ||
            capture != (open->pcm->direction == SND_CAPTURE) ||
            transfer->frames > (count - sizeof(*transfer)) / frame_bytes ||
            (uintptr_t)transfer->buf != sizeof(*transfer))
            result = AETHER_INVALID;
        else {
            /* Ioctl windows grant local access only. Forward a separate PCM
             * buffer so the driver never receives the client's request header
             * or authority to retain its shared scratch window. */
            size_t length = transfer->frames * frame_bytes;
            int64_t created = aether_memory_create(
                length, AETHER_PROT_READ | AETHER_PROT_WRITE);
            result = created < 0 ? (int)created : AETHER_OK;
            if (result == AETHER_OK) {
                aether_handle_t samples = (aether_handle_t)created;
                if (!capture)
                    result = aether_memory_copy(memory, sizeof(*transfer),
                                                samples, 0, length);
                if (result == AETHER_OK)
                    result = pcm_transfer(open, samples, 0, length, &amount,
                                          (flags & AETHER_POSIX_NONBLOCK) != 0);
                if (result == AETHER_OK && capture)
                    result = aether_memory_copy(samples, 0, memory,
                                                sizeof(*transfer), amount);
                (void)aether_destroy_handle(samples);
            }
            if (result == AETHER_OK) {
                transfer->result = (snd_pcm_sframes_t)(amount / frame_bytes);
                *actual = sizeof(*transfer) + (capture ? amount : 0);
            }
        }
    } else if (request == SNDRV_PCM_IOCTL_HW_FREE) {
        result =
            open->configured ? pcm_operation(open, SND_RELEASE) : AETHER_OK;
    } else if (request == SNDRV_PCM_IOCTL_PREPARE) {
        result = pcm_operation(open, SND_PREPARE);
    } else if (request == SNDRV_PCM_IOCTL_START) {
        result = pcm_operation(open, SND_START);
    } else if (request == SNDRV_PCM_IOCTL_DRAIN) {
        result = AETHER_OK;
        if (open->configured && !open->running && open->completed)
            result = pcm_operation(open, SND_START);
        struct snd_pcm_status status;
        while (result == AETHER_OK && open->running) {
            result = pcm_status(open, &status);
            if (result == AETHER_OK && status.state == SNDRV_PCM_STATE_XRUN)
                result = AETHER_CLOSED;
            if (result != AETHER_OK || status.delay == 0)
                break;
            (void)aether_yield();
        }
        if (result == AETHER_OK && open->running)
            result = pcm_operation(open, SND_STOP);
    } else if (request == SNDRV_PCM_IOCTL_DROP) {
        result =
            open->configured ? pcm_operation(open, SND_STOP) : AETHER_INVALID;
    } else if (request == SNDRV_PCM_IOCTL_RESET) {
        result = open->configured ? pcm_operation(open, SND_PREPARE)
                                  : AETHER_INVALID;
    } else if (request == SNDRV_PCM_IOCTL_HWSYNC ||
               request == SNDRV_PCM_IOCTL_TSTAMP ||
               request == SNDRV_PCM_IOCTL_TTSTAMP ||
               request == SNDRV_PCM_IOCTL_USER_PVERSION) {
        result = AETHER_OK;
        if (count != 0)
            *actual = count;
    } else if (request == SNDRV_PCM_IOCTL_STATUS ||
               request == SNDRV_PCM_IOCTL_STATUS_EXT) {
        result = count == sizeof(struct snd_pcm_status)
                     ? pcm_status(open, bytes)
                     : AETHER_INVALID;
        if (result == AETHER_OK)
            *actual = count;
    } else if (request == SNDRV_PCM_IOCTL_DELAY) {
        if (count != sizeof(snd_pcm_sframes_t))
            result = AETHER_INVALID;
        else {
            struct snd_pcm_status status;
            result = pcm_status(open, &status);
            if (result == AETHER_OK) {
                *(snd_pcm_sframes_t *)bytes = status.delay;
                *actual = count;
            }
        }
    } else {
        result = AETHER_NOT_SUPPORTED;
    }
    ulock_unlock(&open->lock);
    return result;
}

int posix_soundclient_write(uint64_t device, uint64_t identifier,
                            uint32_t flags, aether_handle_t memory,
                            uint64_t offset, size_t length, size_t *actual) {
    *actual = 0;
    if (!posix_soundclient_owns(device))
        return AETHER_POSIX_NO_DEVICE;
    struct sound_open *open = open_for(device, identifier);
    if (open == NULL)
        return AETHER_POSIX_NO_DEVICE;
    ulock_lock(&open->lock);
    int result = pcm_transfer(open, memory, offset, length, actual,
                              (flags & AETHER_POSIX_NONBLOCK) != 0);
    ulock_unlock(&open->lock);
    return result;
}

int posix_soundclient_read(uint64_t device, uint64_t identifier, uint32_t flags,
                           aether_handle_t memory, uint64_t offset,
                           size_t length, size_t *actual) {
    *actual = 0;
    if (!posix_soundclient_owns(device))
        return AETHER_POSIX_NO_DEVICE;
    struct sound_open *open = open_for(device, identifier);
    if (open == NULL)
        return AETHER_POSIX_NO_DEVICE;
    ulock_lock(&open->lock);
    int result = AETHER_NOT_SUPPORTED;
    if (open->pcm != NULL && open->configured &&
        open->pcm->direction == SND_CAPTURE)
        result = pcm_transfer(open, memory, offset, length, actual,
                              (flags & AETHER_POSIX_NONBLOCK) != 0);
    ulock_unlock(&open->lock);
    return result;
}

int posix_soundclient_ready(uint64_t device, uint64_t identifier,
                            uint32_t direction, int *ready) {
    *ready = 0;
    struct sound_open *open = open_for(device, identifier);
    if (open == NULL)
        return AETHER_POSIX_NO_DEVICE;
    ulock_lock(&open->lock);
    int result = AETHER_OK;
    if (open->pcm != NULL && open->configured &&
        direction == (open->pcm->direction == SND_PLAYBACK ? 1U : 0U)) {
        struct snd_pcm_status status;
        result = pcm_status(open, &status);
        if (result == AETHER_OK)
            *ready = status.state == SNDRV_PCM_STATE_XRUN ||
                     ((status.state == SNDRV_PCM_STATE_PREPARED ||
                       status.state == SNDRV_PCM_STATE_RUNNING) &&
                      status.avail >= (open->avail_min ? open->avail_min : 1));
    }
    ulock_unlock(&open->lock);
    return result;
}
