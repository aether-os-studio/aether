#include "drmclient.h"

#include "nodes.h"

#include <aether/ambus.h>
#include <aether/display.h>
#include <aether/posix.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdatomic.h>

/* The walk over the bus names, which is the block client's walk with the
 * display's name in front of it. */
#define DRM_NAME_LIMIT 10U

/* How often the walk asks about a name nothing has answered to. */
#define DRM_RETRY_INTERVAL UINT64_C(1000000000)

/* The prefix the walk watches, so that a display arriving or leaving wakes it
 * instead of being waited for on the interval. */
#define DRM_PREFIX "display/"

/* How many answers can be waiting and how many are taken in one pass. */
#define DRM_REPLY_QUEUE 8U
#define DRM_ANSWERS_PER_PASS 8U

/* The cookies the answers are told apart by. */
#define DRM_LOOKUP_COOKIE UINT64_C(1)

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

static struct drm_card cards[DRM_NAME_LIMIT];

/* The queue the answers land on, the channel they are sent to, and the walk's
 * place in it. */
static aether_handle_t queue;
static aether_handle_t reply;
static uintptr_t queue_mapping;
static enum drmclient_phase phase;
static uint64_t lookup_deadline;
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
static uint32_t recheck_next;
/* Whether the lookup in flight is one the walk made or a card asked about
 * again, and which number it is about either way. */
static bool rechecking;
static uint32_t target;

/* The name a device index is asked about. */
static void name_of(uint32_t number, char name[16]) {
    name[0] = 'd';
    name[1] = 'i';
    name[2] = 's';
    name[3] = 'p';
    name[4] = 'l';
    name[5] = 'a';
    name[6] = 'y';
    name[7] = '/';
    name[8] = (char)('0' + (int)number);
    name[9] = 0;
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
    if (mapped < 0)
        return false;
    queue_mapping = (uintptr_t)mapped;
    created = aether_channel_create(queue);
    if (created < 0)
        return false;
    reply = (aether_handle_t)created;
    return true;
}

/* Give back whatever the walk is holding of the display it was talking to. */
static void release_display(void) {
    if (session != 0) {
        (void)aether_destroy_handle(session);
        session = 0;
    }
    if (endpoint != 0) {
        (void)aether_destroy_handle(endpoint);
        endpoint = 0;
    }
}

/* A card's own node, `/dev/dri/card<n>`. */
static void card_node_name(uint32_t number, char name[16]) {
    static const char prefix[] = "dri/card";
    size_t at = 0;
    for (size_t step = 0; step < sizeof(prefix) - 1U; ++step)
        name[at++] = prefix[step];
    name[at++] = (char)('0' + (int)number);
    name[at] = 0;
}

/* The second name the same card is reached by, `/dev/dri/renderD128`. */
static void render_node_name(uint32_t number, char name[16]) {
    static const char prefix[] = "dri/renderD";
    size_t at = 0;
    for (size_t step = 0; step < sizeof(prefix) - 1U; ++step)
        name[at++] = prefix[step];
    /* The number is three digits and is written a digit at a time, so that a
     * machine with a second card answers `renderD129` and not `renderD21`. */
    uint32_t node = AETHER_DRM_RENDER_BASE + number;
    name[at++] = (char)('0' + (int)((node / 100U) % 10U));
    name[at++] = (char)('0' + (int)((node / 10U) % 10U));
    name[at++] = (char)('0' + (int)(node % 10U));
    name[at] = 0;
}

/* Both names of one card, published together. */
static void publish(uint32_t number) {
    struct posix_device node = {.mode = 0020666U,
                                .device = AETHER_DEVICE_DRM_CARD(number),
                                .subsystem = "drm"};
    card_node_name(number, node.name);
    (void)posix_nodes_devtmpfs_publish(&node);
    node.device = AETHER_DEVICE_DRM_RENDER(number);
    render_node_name(number, node.name);
    (void)posix_nodes_devtmpfs_publish(&node);
}

/* A card the bus no longer answers for: both of its nodes leave devtmpfs, so
 * that a card put back is published again under the names it had. */
static void lost(uint32_t number) {
    if (!cards[number].present)
        return;
    cards[number].present = false;
    char name[16];
    card_node_name(number, name);
    posix_nodes_devtmpfs_unpublish(name);
    render_node_name(number, name);
    posix_nodes_devtmpfs_unpublish(name);
    /* `display/<n>`, and the limit on the names bounds the digits to one. */
    char service[DRM_NAME_LIMIT];
    name_of(number, service);
    const char head[] = "drm: ";
    const char tail[] = " is gone";
    char message[sizeof(head) + sizeof(service) + sizeof(tail)];
    size_t length = 0;
    memcpy(message, head, sizeof(head) - 1);
    length += sizeof(head) - 1;
    memcpy(message + length, service, sizeof(service) - 1);
    length += sizeof(service) - 1;
    memcpy(message + length, tail, sizeof(tail));
    length += sizeof(tail) - 1;
    (void)aether_log_print(AETHER_LOG_INFO, message, length);
}

/* A display has been found: its nodes are published, and when it was the walk
 * that found it, the walk moves on to the next name. */
static void found(const struct aether_display_identity *identity) {
    uint32_t number = target;
    bool walked = !rechecking;
    rechecking = false;
    if (number >= DRM_NAME_LIMIT)
        return;
    cards[number].identity = *identity;
    cards[number].present = true;
    publish(number);
    phase = DRM_IDLE;
    if (!walked)
        return;
    ++index;
    /* Asked about the next name at once rather than on the next interval: a
     * machine whose first card answered has said nothing about whether it has a
     * second, and waiting a second to find out would be waiting to discover a
     * card it could have published. */
    lookup_deadline = 0;
}

/* What the display said about itself, taken out of the memory it made for the
 * answer. */
static void take_identity(const struct aether_completion *completion,
                          aether_handle_t memory, size_t length,
                          struct aether_display_identity *identity) {
    size_t wanted = sizeof(*identity);
    if (length < wanted || memory == 0 ||
        completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0)
        return;
    int64_t window = aether_map_any(0, memory, 0, length, AETHER_PROT_READ);
    if (window < 0)
        return;
    memcpy(identity, (const void *)(uintptr_t)window, wanted);
    (void)aether_unmap(0, (uint64_t)window, length);
}

/* Ask the bus again about a published card: one nothing answers to went away,
 * one that answers again came back. */
static void recheck(void) {
    while (recheck_next < index) {
        uint32_t number = recheck_next++;
        char name[16];
        name_of(number, name);
        if (ambus_lookup(bus, reply, name, DRM_LOOKUP_COOKIE) != AETHER_OK)
            continue;
        rechecking = true;
        target = number;
        phase = DRM_RESOLVING;
        return;
    }
    recheck_pending = false;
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
    if (phase != DRM_IDLE)
        return AETHER_OK;
    if (recheck_pending) {
        recheck();
        if (phase == DRM_RESOLVING)
            return AETHER_OK;
    }
    if (index >= DRM_NAME_LIMIT)
        return AETHER_OK;
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < 0)
        return (int)now;
    if ((uint64_t)now < lookup_deadline)
        return AETHER_OK;
    lookup_deadline = (uint64_t)now + DRM_RETRY_INTERVAL;
    rechecking = false;
    target = index;
    char name[16];
    name_of(target, name);
    int result = ambus_lookup(bus, reply, name, DRM_LOOKUP_COOKIE);
    if (result != AETHER_OK)
        return result;
    phase = DRM_RESOLVING;
    return AETHER_OK;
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
    return card < index && cards[card].present;
}

bool posix_drmclient_watching(void) {
    return queue_mapping != 0 && phase != DRM_IDLE;
}

void posix_drmclient_observe(struct aether_queue_wait *wait) {
    if (queue_mapping == 0) {
        *wait = (struct aether_queue_wait){0, 0};
        return;
    }
    const struct aether_queue_header *header =
        (const struct aether_queue_header *)queue_mapping;
    *wait = (struct aether_queue_wait){
        queue, atomic_load_explicit(&header->tail, memory_order_acquire)};
}

int posix_drmclient_card(uint32_t minor) {
    uint32_t card = minor >= AETHER_DRM_RENDER_BASE
                        ? minor - AETHER_DRM_RENDER_BASE
                        : minor;
    return card < index && cards[card].present ? (int)card : -1;
}

bool posix_drmclient_identity(uint32_t minor,
                              struct aether_display_identity *identity) {
    int card = posix_drmclient_card(minor);
    if (card < 0)
        return false;
    if (identity != NULL)
        *identity = cards[card].identity;
    return true;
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
    return aether_display_request(session, AETHER_DISPLAY_IDENTITY, 0,
                                  arguments) == AETHER_OK;
}

/* The answer to the question about the display, and the end of the walk for
 * that name: the card is published and the next name is asked about. */
static void identified(const struct aether_completion *completion,
                       aether_handle_t capability,
                       const struct aether_display_control *control) {
    struct aether_display_identity identity = {0};
    if (control->status == AETHER_OK && capability != 0)
        take_identity(completion, capability, (size_t)control->arguments[0],
                      &identity);
    if (capability != 0)
        (void)aether_destroy_handle(capability);
    release_display();
    found(&identity);
}

/* An answer arrived, and what it is decides what happens to it. */
static void answered(const struct aether_completion *completion,
                     aether_handle_t capability) {
    struct aether_display_control control;
    if (aether_display_decode(completion, &control) != AETHER_OK) {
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
            return;
        }
        /* The connection did not come back, or the question did not go out. */
        release_display();
        if (rechecking) {
            /* A card asked about again that will not answer is one it cannot
             * be reached at any more, whatever the bus said about its name. */
            rechecking = false;
            if (target < DRM_NAME_LIMIT)
                lost(target);
            phase = DRM_IDLE;
            return;
        }
        found(&(struct aether_display_identity){0});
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
        /* The bus answers the subscription on cookie zero, which a display's
         * own answers carry too: decoding it is what tells them apart. */
        if (completion.cookie == 0) {
            struct ambus_control notice;
            if (ambus_decode(&completion, &notice) == AETHER_OK &&
                notice.operation == AMBUS_NOTICE) {
                /* Something under the prefix appeared or went away: the cards
                 * already published are asked about again. */
                recheck_pending = true;
                recheck_next = 0;
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                continue;
            }
        }
        /* The lookup's answer is the one that carries a channel: what the bus
         * names is the service, and the channel to it is what the connection
         * request goes out on. */
        if (phase == DRM_RESOLVING && completion.cookie == DRM_LOOKUP_COOKIE) {
            struct ambus_control control;
            bool answered = capability != 0 &&
                            completion.flags == AETHER_COMPLETION_CHANNEL &&
                            ambus_decode(&completion, &control) == AETHER_OK &&
                            control.operation == AMBUS_LOOKUP &&
                            control.status == AETHER_OK;
            bool rechecked = rechecking;
            uint32_t number = target;
            if (answered) {
                if (rechecked && number < DRM_NAME_LIMIT &&
                    cards[number].present) {
                    /* A card still there is reached by what it already
                     * answered with: this channel is a second way in. */
                    (void)aether_destroy_handle(capability);
                    rechecking = false;
                    phase = DRM_IDLE;
                    continue;
                }
                endpoint = capability;
                int asked = aether_display_connect(endpoint, reply,
                                                   AETHER_DISPLAY_CONSOLE, 0);
                if (asked == AETHER_OK) {
                    /* What is left of the walk's own question is nothing, and
                     * a card put back is a card found again. */
                    phase = DRM_CONNECTING;
                    continue;
                }
                release_display();
            } else if (capability != 0) {
                (void)aether_destroy_handle(capability);
            }
            /* Nothing answers to that name yet, so the walk stays where it is:
             * a driver that registers later is still found, and a machine with
             * no display pays one message per interval. */
            rechecking = false;
            if (rechecked && number < DRM_NAME_LIMIT)
                lost(number);
            phase = DRM_IDLE;
            continue;
        }
        answered(&completion, capability);
    }
    return work;
}
