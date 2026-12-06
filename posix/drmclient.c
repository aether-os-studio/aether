#include "drmclient.h"

#include "nodes.h"

#include <aether/ambus.h>
#include <aether/display.h>
#include <aether/format.h>
#include <aether/lock.h>
#include <aether/umalloc.h>
#include <aether/posix.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdatomic.h>

/* The walk over the bus names, which is the block client's walk with the
 * display's name in front of it. */

/* How often the walk asks about a name nothing has answered to. */
#define DRM_RETRY_INTERVAL UINT64_C(1000000000)
#define DRM_ANSWER_TIMEOUT UINT64_C(3000000000)

/* The prefix the walk watches, so that a display arriving or leaving wakes it
 * instead of being waited for on the interval. */
#define DRM_PREFIX "display/"

/* How many answers can be waiting and how many are taken in one pass. */
#define DRM_REPLY_QUEUE 8U
#define DRM_ANSWERS_PER_PASS 8U

enum drmclient_phase {
    /* Nothing has been asked, and the clock is being waited on before the bus
       is asked again -- either because it has not been handed over or because
       the name is not there yet. */
    DRM_IDLE,
    /* The bus has been asked whether anything answers to the name. */
    DRM_RESOLVING,
    /* The display has been asked for a connection. */
    DRM_CONNECTING,
    /* The display has been asked what it is. */
    DRM_IDENTIFYING,
};

/* One display the walk found, and what it said it is. */
struct drm_card {
    struct aether_display_identity identity;
    /* Whether the bus still answers for it: a card that went away keeps its
     * number and what it said it was, so a card put back is the same card. */
    bool present;
};

static struct drm_card *cards;
static size_t card_count;
static struct ulock cards_lock = ULOCK_INITIALIZER;

static bool lookup_card(uint32_t number,
                        struct aether_display_identity *identity) {
    ulock_lock(&cards_lock);
    bool found = number < card_count && cards[number].present;
    if (found && identity)
        *identity = cards[number].identity;
    ulock_unlock(&cards_lock);
    return found;
}

/* The queue the answers land on, the channel they are sent to, and the walk's
 * place in it. */
static aether_handle_t queue;
static aether_handle_t reply;
static aether_handle_t display_reply;
static uintptr_t queue_mapping;
static enum drmclient_phase phase;
static uint64_t lookup_deadline;
static uint64_t answer_deadline;
/* Cookie zero is reserved for bus notices. Late replies from an expired
 * probe must not be mistaken for replies about the current card. */
static uint64_t probe_cookie;
/* Which name is being asked about, and so how many cards have been found: the
 * names are asked in order and one that answers makes a card, so the cards are
 * the numbers below this one. */
static uint32_t index;
/* The display the last name answered with, and the connection to it that the
 * identity is asked over. */
static aether_handle_t endpoint;
static aether_handle_t session;
static aether_handle_t bus;
/* Whether the bus was asked to call this walk back about the prefix, which is
 * what makes a display that arrives later give up polling for it. */
static bool watching;
/* A notice named something under the prefix, so the cards already published
 * are asked about again: the one that changed may be one of them. */
static bool recheck_pending;
static bool recheck_retry;
static uint64_t recheck_deadline;
static uint32_t recheck_next;
/* Whether the lookup in flight is one the walk made or a card asked about
 * again, and which number it is about either way. */
static bool rechecking;
static uint32_t target;

/* The name a device index is asked about. */
static void name_of(uint32_t number, char name[16]) {
    usnprintf(name, 16, "display/%u", number);
}

static void log_probe(enum aether_log_level level, const char *step,
                      int result) {
    char message[96];
    int length = usnprintf(message, sizeof(message),
                           "drm: display/%u %s (%d)\n", target, step, result);
    if (length > 0)
        (void)aether_log_print(level, message, (size_t)length);
}

/* The queue and the channel over it, made once. */
static bool open_ends(void) {
    if (queue_mapping != 0)
        return true;
    int64_t created = aether_queue_create(DRM_REPLY_QUEUE);
    if (created < 0)
        return false;
    queue = (aether_handle_t)created;
    int64_t mapped = aether_queue_map(queue, 0, 0);
    if (mapped < 0) {
        (void)aether_destroy_handle(queue);
        return false;
    }
    created = aether_channel_create(queue);
    if (created < 0) {
        const struct aether_queue_header *header =
            (const void *)(uintptr_t)mapped;
        (void)aether_unmap(0, (uintptr_t)mapped, header->mapping_size);
        (void)aether_destroy_handle(queue);
        return false;
    }
    reply = (aether_handle_t)created;
    queue_mapping = (uintptr_t)mapped;
    return true;
}

/* Give back whatever the walk is holding of the display it was talking to. */
static void release_display(void) {
    if (display_reply != 0) {
        (void)aether_channel_close(display_reply);
        (void)aether_destroy_handle(display_reply);
        display_reply = 0;
    }
    if (session != 0) {
        (void)aether_destroy_handle(session);
        session = 0;
    }
    if (endpoint != 0) {
        (void)aether_destroy_handle(endpoint);
        endpoint = 0;
    }
}

static void retry_probe(void) {
    release_display();
    if (rechecking)
        recheck_retry = true;
    rechecking = false;
    phase = DRM_IDLE;
}

/* A card's own node, `/dev/dri/card<n>`. */
static void card_node_name(uint32_t number, char name[16]) {
    usnprintf(name, 16, "dri/card%u", number);
}

/* The second name the same card is reached by, `/dev/dri/renderD128`. */
static void render_node_name(uint32_t number, char name[16]) {
    usnprintf(name, 16, "dri/renderD%u", AETHER_DRM_RENDER_BASE + number);
}

/* Publish the render node before the KMS card can trigger a udev consumer. */
static int publish(uint32_t number) {
    struct posix_device node = {.mode = 0020666U,
                                .device = AETHER_DEVICE_DRM_RENDER(number),
                                .subsystem = "drm"};
    render_node_name(number, node.name);
    int result = posix_nodes_devtmpfs_publish(&node);
    if (result != AETHER_OK && result != AETHER_EXISTS)
        return result;
    node.device = AETHER_DEVICE_DRM_CARD(number);
    card_node_name(number, node.name);
    result = posix_nodes_devtmpfs_publish(&node);
    return result == AETHER_EXISTS ? AETHER_OK : result;
}

/* A card the bus no longer answers for: both of its nodes leave devtmpfs, so
 * that a card put back is published again under the names it had. */
static void lost(uint32_t number) {
    ulock_lock(&cards_lock);
    bool present = number < card_count && cards[number].present;
    if (present)
        cards[number].present = false;
    ulock_unlock(&cards_lock);
    if (!present)
        return;
    char name[16];
    card_node_name(number, name);
    posix_nodes_devtmpfs_unpublish(name);
    render_node_name(number, name);
    posix_nodes_devtmpfs_unpublish(name);
    char message[sizeof("drm: display/4294967295 is gone")];
    int length =
        usnprintf(message, sizeof(message), "drm: display/%u is gone", number);
    if (length > 0)
        (void)aether_log_print(AETHER_LOG_INFO, message, (size_t)length);
}

/* A display has been found: its nodes are published, and when it was the walk
 * that found it, the walk moves on to the next name. */
static void found(const struct aether_display_identity *identity) {
    uint32_t number = target;
    ulock_lock(&cards_lock);
    if (number >= card_count) {
        size_t count = (size_t)number + 1;
        struct drm_card *grown = urealloc(cards, count * sizeof(*cards));
        if (!grown) {
            ulock_unlock(&cards_lock);
            retry_probe();
            return;
        }
        memset(grown + card_count, 0, (count - card_count) * sizeof(*cards));
        cards = grown;
        card_count = count;
    }
    cards[number].identity = *identity;
    cards[number].present = true;
    ulock_unlock(&cards_lock);
    int result = publish(number);
    if (result != AETHER_OK) {
        log_probe(AETHER_LOG_WARN, "devtmpfs publish failed", result);
        lost(number);
        retry_probe();
        return;
    }
    log_probe(AETHER_LOG_INFO, "DRM nodes ready", AETHER_OK);
    phase = DRM_IDLE;
    if (rechecking) {
        rechecking = false;
        return;
    }
    ++index;
    /* Asked about the next name at once rather than on the next interval: a
     * machine whose first card answered has said nothing about whether it has a
     * second, and waiting a second to find out would be waiting to discover a
     * card it could have published. */
    lookup_deadline = 0;
}

/* What the display said about itself, taken out of the memory it made for the
 * answer. */
static bool take_identity(const struct aether_completion *completion,
                          aether_handle_t memory, size_t length,
                          struct aether_display_identity *identity) {
    size_t wanted = sizeof(*identity);
    if (length < wanted || memory == 0 ||
        completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 || completion->length != length)
        return false;
    int64_t window = aether_map_any(0, memory, 0, length, AETHER_PROT_READ);
    if (window < 0)
        return false;
    memcpy(identity, (const void *)(uintptr_t)window, wanted);
    (void)aether_unmap(0, (uint64_t)window, length);
    return true;
}

/* Ask the bus again about a published card: one nothing answers to went away,
 * one that answers again came back. */
static int ask_bus(uint32_t number, uint64_t now) {
    char name[16];
    name_of(number, name);
    if (++probe_cookie == 0)
        ++probe_cookie;
    int result = ambus_lookup(bus, reply, name, probe_cookie);
    if (result == AETHER_OK) {
        target = number;
        phase = DRM_RESOLVING;
        answer_deadline = now + DRM_ANSWER_TIMEOUT;
    }
    return result;
}

static void recheck(uint64_t now) {
    while (recheck_next < index) {
        uint32_t number = recheck_next++;
        if (ask_bus(number, now) != AETHER_OK) {
            recheck_retry = true;
            continue;
        }
        rechecking = true;
        return;
    }
    /* Finish checking the other cards before retrying a returning card. */
    recheck_pending = recheck_retry;
    recheck_retry = false;
    recheck_next = 0;
    recheck_deadline = now + DRM_RETRY_INTERVAL;
}

int posix_drmclient_start(aether_handle_t bus_handle) {
    bus = bus_handle;
    if (bus == 0)
        return AETHER_OK;
    if (queue_mapping == 0 && !open_ends())
        return AETHER_LIMIT;
    /* Asking the bus to call back is what makes a display that arrives after
     * the walk give up polling for it; a bus that refuses leaves the walk. */
    if (!watching && ambus_watch(bus, reply, DRM_PREFIX, 0) == AETHER_OK)
        watching = true;
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < 0)
        return (int)now;
    if (phase != DRM_IDLE) {
        if ((uint64_t)now < answer_deadline)
            return AETHER_OK;
        const char *step = phase == DRM_RESOLVING    ? "lookup timed out"
                           : phase == DRM_CONNECTING ? "connect timed out"
                                                     : "identity timed out";
        log_probe(AETHER_LOG_WARN, step, AETHER_TIMED_OUT);
        retry_probe();
    }
    if (recheck_pending && (uint64_t)now >= recheck_deadline) {
        recheck((uint64_t)now);
        if (phase == DRM_RESOLVING)
            return AETHER_OK;
    }
    if (index >= AETHER_DRM_RENDER_BASE)
        return AETHER_OK;
    if ((uint64_t)now < lookup_deadline)
        return AETHER_OK;
    lookup_deadline = (uint64_t)now + DRM_RETRY_INTERVAL;
    rechecking = false;
    return ask_bus(index, (uint64_t)now);
}

bool posix_drmclient_owns(uint64_t device) {
    if (AETHER_DEVICE_MAJOR(device) != AETHER_MAJOR_DRM)
        return false;
    /* A device is one of this server's if it is one of the two names a card the
     * walk has published answers to: the card itself, or the render node that
     * is the same card's number past the render base. */
    uint32_t minor = AETHER_DEVICE_MINOR(device);
    uint32_t card = minor >= AETHER_DRM_RENDER_BASE
                        ? minor - AETHER_DRM_RENDER_BASE
                        : minor;
    return lookup_card(card, NULL);
}

bool posix_drmclient_watching(void) { return queue_mapping != 0; }

void posix_drmclient_observe(struct aether_queue_wait *wait) {
    if (queue_mapping == 0) {
        *wait = (struct aether_queue_wait){0, 0};
        return;
    }
    const struct aether_queue_header *header =
        (const struct aether_queue_header *)queue_mapping;
    *wait = (struct aether_queue_wait){queue, aether_queue_sequence(header)};
}

int posix_drmclient_card(uint32_t minor) {
    uint32_t card = minor >= AETHER_DRM_RENDER_BASE
                        ? minor - AETHER_DRM_RENDER_BASE
                        : minor;
    return lookup_card(card, NULL) ? (int)card : -1;
}

bool posix_drmclient_identity(uint32_t minor,
                              struct aether_display_identity *identity) {
    uint32_t card = minor >= AETHER_DRM_RENDER_BASE
                        ? minor - AETHER_DRM_RENDER_BASE
                        : minor;
    return lookup_card(card, identity);
}

/* The answer to the connection request, which is where the walk finds out
 * whether it may ask the display anything at all. */
static bool connected(aether_handle_t capability,
                      const struct aether_display_control *control) {
    if (control->status != AETHER_OK || capability == 0) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        return false;
    }
    session = capability;
    uint64_t arguments[AETHER_DISPLAY_SLOTS] = {0};
    return aether_display_request(session, AETHER_DISPLAY_IDENTITY,
                                  probe_cookie, arguments) == AETHER_OK;
}

/* The answer to the question about the display, and the end of the walk for
 * that name: the card is published and the next name is asked about. */
static void identified(const struct aether_completion *completion,
                       aether_handle_t capability,
                       const struct aether_display_control *control) {
    struct aether_display_identity identity;
    bool ready = control->status == AETHER_OK &&
                 take_identity(completion, capability,
                               (size_t)control->arguments[0], &identity);
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    if (!ready) {
        retry_probe();
        return;
    }
    release_display();
    found(&identity);
}

/* An answer arrived, and what it is decides what happens to it. */
static void answered(const struct aether_completion *completion,
                     aether_handle_t capability) {
    struct aether_display_control control;
    if (completion->cookie != probe_cookie ||
        aether_display_decode(completion, &control) != AETHER_OK) {
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        return;
    }
    if (control.operation == AETHER_DISPLAY_CONNECT) {
        if (phase != DRM_CONNECTING) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            return;
        }
        if (connected(capability, &control)) {
            phase = DRM_IDENTIFYING;
            answer_deadline = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                              DRM_ANSWER_TIMEOUT;
            return;
        }
        retry_probe();
        return;
    }
    if (control.operation == AETHER_DISPLAY_IDENTITY) {
        if (phase != DRM_IDENTIFYING) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            return;
        }
        identified(completion, capability, &control);
        return;
    }
    if (capability != 0)
        (void)aether_destroy_handle(capability);
}

bool posix_drmclient_poll(void) {
    if (queue_mapping == 0)
        return false;
    bool work = false;
    for (size_t pass = 0; pass < DRM_ANSWERS_PER_PASS; ++pass) {
        struct aether_completion completion;
        aether_handle_t capability;
        int result = aether_queue_receive(
            queue, (const struct aether_queue_header *)queue_mapping,
            &completion, &capability);
        if (result != AETHER_OK)
            break;
        work = true;
        /* The subscription and notifications use cookie zero. */
        if (completion.cookie == 0) {
            struct ambus_control notice;
            if (ambus_decode(&completion, &notice) == AETHER_OK &&
                notice.operation == AMBUS_NOTICE) {
                /* Something under the prefix appeared or went away: the cards
                 * already published are asked about again. */
                recheck_pending = true;
                recheck_retry = false;
                recheck_next = 0;
                recheck_deadline = 0;
                lookup_deadline = 0;
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                continue;
            }
        }
        /* The lookup's answer is the one that carries a channel: what the bus
         * names is the service, and the channel to it is what the connection
         * request goes out on. */
        if (phase == DRM_RESOLVING && completion.cookie == probe_cookie) {
            struct ambus_control control;
            bool answered = capability != 0 &&
                            completion.flags == AETHER_COMPLETION_CHANNEL &&
                            ambus_decode(&completion, &control) == AETHER_OK &&
                            control.operation == AMBUS_LOOKUP &&
                            control.status == AETHER_OK;
            bool rechecked = rechecking;
            uint32_t number = target;
            if (answered) {
                if (rechecked && number < AETHER_DRM_RENDER_BASE &&
                    lookup_card(number, NULL)) {
                    /* A card still there is reached by what it already
                     * answered with: this channel is a second way in. */
                    (void)aether_destroy_handle(capability);
                    rechecking = false;
                    phase = DRM_IDLE;
                    continue;
                }
                endpoint = capability;
                int64_t created = aether_channel_create(queue);
                int asked = (int)created;
                if (created >= 0) {
                    display_reply = (aether_handle_t)created;
                    asked = aether_display_connect(endpoint, display_reply,
                                                   AETHER_DISPLAY_CONSOLE,
                                                   probe_cookie);
                }
                if (asked == AETHER_OK) {
                    /* What is left of the walk's own question is nothing, and
                     * a card put back is a card found again. */
                    phase = DRM_CONNECTING;
                    answer_deadline =
                        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                        DRM_ANSWER_TIMEOUT;
                    continue;
                }
                log_probe(AETHER_LOG_WARN, "connect request failed", asked);
                retry_probe();
                continue;
            }
            if (capability != 0) {
                (void)aether_destroy_handle(capability);
            }
            /* Nothing answers to that name yet, so the walk stays where it is:
             * a driver that registers later is still found, and a machine with
             * no display pays one message per interval. */
            rechecking = false;
            if (rechecked && number < AETHER_DRM_RENDER_BASE)
                lost(number);
            phase = DRM_IDLE;
            continue;
        }
        answered(&completion, capability);
    }
    return work;
}
