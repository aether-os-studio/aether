#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/string.h>
#include <aether/lock.h>
#include <drmdrv.h>
#include <drmioctl.h>

/* The card node, as a program that has one open reaches it. */

/* One connection to the display service, which is what a card node is. */
struct drmdrv_connection {
    struct drmdrv_connection *next;
    unsigned int names;
    unsigned int users;
    struct ulock lock;
    struct drmdrv drm;
};

struct drmdrv_card {
    int descriptor;
    /* Which card the descriptor names. */
    uint32_t number;
    struct drmdrv_connection *connection;
};

/* Descriptor lookup is independent of how many nodes a renderer opens.
 * Connections stay at fixed addresses while the hash table grows. */
static struct uhashmap cards;
static struct drmdrv_connection *connections;
static struct ulock cards_lock = ULOCK_INITIALIZER;

static void connection_release(struct drmdrv_connection *connection) {
    struct drmdrv_connection **link = &connections;
    while (*link != connection)
        link = &(*link)->next;
    *link = connection->next;
    drmdrv_close(&connection->drm);
    ufree(connection);
}

/* Which card a device node is a name for, from the number in the device the
 * program opened. */
static uint32_t card_number(uint32_t minor) {
    return minor >= AETHER_DRM_RENDER_BASE ? minor - AETHER_DRM_RENDER_BASE
                                           : minor;
}

/* The bootstrap the program was started with, which is how the display service
 * is found: see `aether_entry_bootstrap`. */
static int connect_card(struct drmdrv_card *card) {
    const struct aether_bootstrap *bootstrap = aether_entry_bootstrap();
    if (bootstrap == NULL || bootstrap->endpoint == 0)
        return AETHER_NOT_SUPPORTED;
    /* `display/<n>`, written out rather than formatted: there is no `printf` in
     * the freestanding build of this library, and the name is eight characters
     * and a digit. */
    char name[16];
    name[0] = 'd';
    name[1] = 'i';
    name[2] = 's';
    name[3] = 'p';
    name[4] = 'l';
    name[5] = 'a';
    name[6] = 'y';
    name[7] = '/';
    name[8] = (char)('0' + (int)(card->number % 10U));
    name[9] = 0;
    int64_t endpoint =
        ambus_resolve(bootstrap->endpoint, name, UINT64_C(5000000000));
    if (endpoint < 0)
        return (int)endpoint;
    struct drmdrv_connection *connection = ucalloc(1, sizeof(*connection));
    if (connection == NULL) {
        (void)aether_destroy_handle((aether_handle_t)endpoint);
        return AETHER_NO_MEMORY;
    }
    /* The cookie is the descriptor, which is what DRM would use: it appears in
     * nothing the device sends back, and its only job is to be a value the
     * caller can recognise its own connection by while it is being made. */
    int result = drmdrv_open(&connection->drm, (aether_handle_t)endpoint,
                             (uint64_t)(uint32_t)card->descriptor);
    (void)aether_destroy_handle((aether_handle_t)endpoint);
    if (result != AETHER_OK) {
        ufree(connection);
        return result;
    }
    connection->next = connections;
    connections = connection;
    connection->names = 1;
    card->connection = connection;
    return AETHER_OK;
}

static struct drmdrv_card *card_of(int descriptor) {
    return descriptor < 0 ? NULL : uhashmap_get(&cards, (uint32_t)descriptor);
}

static int card_acquire(int descriptor, uint32_t number,
                        struct drmdrv_card **out) {
    *out = card_of(descriptor);
    if (*out != NULL)
        return AETHER_OK;
    if (!uhashmap_reserve(&cards, cards.count + 1))
        return AETHER_NO_MEMORY;
    struct drmdrv_card *card = ucalloc(1, sizeof(*card));
    if (card == NULL)
        return AETHER_NO_MEMORY;
    card->descriptor = descriptor;
    card->number = card_number(number);
    int result = connect_card(card);
    if (result != AETHER_OK) {
        ufree(card);
        return result;
    }
    if (!uhashmap_put(&cards, (uint32_t)descriptor, card)) {
        connection_release(card->connection);
        ufree(card);
        return AETHER_NO_MEMORY;
    }
    *out = card;
    return AETHER_OK;
}

/* One card, named twice: `name` is filled in as a second entry for the card
 * `card` already stands for, so that `descriptor` answers with the connection
 * the original descriptor answers with. */
static void card_name(struct drmdrv_card *name, const struct drmdrv_card *card,
                      int descriptor) {
    *name = (struct drmdrv_card){.descriptor = descriptor,
                                 .number = card->number,
                                 .connection = card->connection};
    ++name->connection->names;
}

static int connection_get(int descriptor, uint32_t number, bool create,
                          struct drmdrv_connection **out) {
    ulock_lock(&cards_lock);
    struct drmdrv_card *card = card_of(descriptor);
    int status = card != NULL ? AETHER_OK : AETHER_NOT_FOUND;
    if (create)
        status = card_acquire(descriptor, number, &card);
    if (status == AETHER_OK) {
        *out = card->connection;
        ++(*out)->users;
    }
    ulock_unlock(&cards_lock);
    if (status == AETHER_OK)
        ulock_lock(&(*out)->lock);
    return status;
}

static void connection_put(struct drmdrv_connection *connection) {
    ulock_unlock(&connection->lock);
    ulock_lock(&cards_lock);
    if (--connection->users == 0 && connection->names == 0)
        connection_release(connection);
    ulock_unlock(&cards_lock);
}

static int card_close(int descriptor);

/* The machine's renderer, asked for through a card node. */
int drmdrv_card_capset(int descriptor, struct drmdrv_renderer *info, void *blob,
                       size_t length, size_t *written) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_connection *connection;
    int status = connection_get(descriptor, 0, true, &connection);
    if (status != AETHER_OK)
        return status;
    status = drmdrv_capset(&connection->drm, info, blob, length, written);
    connection_put(connection);
    return status;
}

int drmdrv_card_parameter(int descriptor, uint32_t parameter, uint64_t *value) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_connection *connection;
    int status = connection_get(descriptor, 0, true, &connection);
    if (status != AETHER_OK)
        return status;
    status = drmdrv_parameter(&connection->drm, parameter, value);
    connection_put(connection);
    return status;
}

int drmdrv_card_connect(int descriptor, uint32_t number) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_card *card;
    ulock_lock(&cards_lock);
    int status = card_acquire(descriptor, number, &card);
    ulock_unlock(&cards_lock);
    return status;
}

/* The one entry point that matters: every ioctl a program makes on a card node
 * arrives here, and the connection is made on the first one. */
int drmdrv_card_ioctl(int descriptor, uint32_t number, unsigned long request,
                      void *argument) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_connection *connection;
    int status = connection_get(descriptor, number, true, &connection);
    if (status != AETHER_OK)
        return status;
    status = drmdrv_ioctl(&connection->drm, request, argument);
    connection_put(connection);
    return status;
}

int drmdrv_card_buffer_memory(int descriptor, uint32_t number, uint32_t handle,
                              aether_handle_t *memory, uint64_t *size) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_connection *connection;
    int status = connection_get(descriptor, number, true, &connection);
    if (status != AETHER_OK)
        return status;
    status = drmdrv_buffer_memory(&connection->drm, handle, memory, size);
    connection_put(connection);
    return status;
}

int drmdrv_card_buffer_import(int descriptor, uint32_t number,
                              aether_handle_t memory, uint64_t length,
                              uint32_t *handle) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_connection *connection;
    int status = connection_get(descriptor, number, true, &connection);
    if (status != AETHER_OK)
        return status;
    struct drmdrv_buffer buffer;
    int result =
        drmdrv_buffer_import(&connection->drm, memory, length, &buffer);
    connection_put(connection);
    if (result != AETHER_OK)
        return result;
    if (handle != NULL)
        *handle = buffer.handle;
    return AETHER_OK;
}

/* Tells the table that a descriptor the server has just copied names the same
 * card as the one it was copied from. */
static int card_dup(int descriptor, int copy) {
    struct drmdrv_card *card = card_of(descriptor);
    if (card == NULL)
        return AETHER_NOT_FOUND;
    if (copy < 0)
        return AETHER_INVALID;
    if (copy == descriptor)
        return AETHER_OK;
    /* The copy may be a number that was a name for something else a moment ago:
     * descriptor numbers are reused, and the name that was here is one the
     * program has already given up -- which is why nothing has told this table
     * about it. */
    struct drmdrv_card *replaced = card_of(copy);
    if (replaced != NULL)
        (void)card_close(copy);
    struct drmdrv_card *slot = ucalloc(1, sizeof(*slot));
    if (slot == NULL)
        return AETHER_NO_MEMORY;
    if (!uhashmap_put(&cards, (uint32_t)copy, slot)) {
        ufree(slot);
        return AETHER_NO_MEMORY;
    }
    card_name(slot, card, copy);
    return AETHER_OK;
}

int drmdrv_card_dup(int descriptor, int copy) {
    ulock_lock(&cards_lock);
    int status = card_dup(descriptor, copy);
    ulock_unlock(&cards_lock);
    return status;
}

/* The events a card has finished, written out the way DRM writes them: what a
 * program reads off the descriptor it opened the card with. */
size_t drmdrv_pack_events(struct drmdrv *drm, void *buffer, size_t size) {
    const size_t stride = sizeof(struct drm_event_vblank);
    size_t written = 0;
    while (size - written >= stride) {
        struct drmdrv_event event;
        if (!drmdrv_event_read(drm, &event))
            break;
        struct drm_event_vblank record = {
            .base = {.type = DRM_EVENT_FLIP_COMPLETE,
                     .length = (uint32_t)stride},
            .user_data = event.user_data,
            .tv_sec = event.tv_sec,
            .tv_usec = event.tv_usec,
            .sequence = event.sequence,
            .crtc_id = event.crtc};
        memcpy((uint8_t *)buffer + written, &record, stride);
        written += stride;
    }
    return written;
}

/* `mmap` on a card, which is a lookup and not a mapping. */
int drmdrv_card_map(int descriptor, uint64_t offset, size_t size,
                    void **address) {
    struct drmdrv_connection *connection;
    int status = connection_get(descriptor, 0, false, &connection);
    if (status != AETHER_OK)
        return status;
    bool mapped =
        drmdrv_buffer_mapped(&connection->drm, (uintptr_t)offset, size);
    connection_put(connection);
    if (mapped && address != NULL)
        *address = (void *)(uintptr_t)offset;
    return mapped ? AETHER_OK : AETHER_INVALID;
}

bool drmdrv_card_mapped(uintptr_t address, size_t size) {
    bool mapped = false;
    ulock_lock(&cards_lock);
    for (struct drmdrv_connection *connection = connections; connection != NULL;
         connection = connection->next) {
        ulock_lock(&connection->lock);
        mapped = drmdrv_buffer_mapped(&connection->drm, address, size);
        ulock_unlock(&connection->lock);
        if (mapped)
            break;
    }
    ulock_unlock(&cards_lock);
    return mapped;
}

int drmdrv_card_pending(int descriptor, bool *pending) {
    struct drmdrv_connection *connection;
    int status = connection_get(descriptor, 0, false, &connection);
    if (status != AETHER_OK)
        return status;
    /* Asking the device is part of answering: an answer that arrived while the
     * program was elsewhere is on the connection's queue and has not been
     * turned into an event yet, so a caller that skipped this would be told
     * there is nothing to read until it read something. */
    (void)drmdrv_poll(&connection->drm);
    *pending = drmdrv_event_count(&connection->drm) != 0;
    connection_put(connection);
    return AETHER_OK;
}

int drmdrv_card_read(int descriptor, void *buffer, size_t size, bool wait,
                     size_t *actual) {
    struct drmdrv_connection *connection;
    int status = connection_get(descriptor, 0, false, &connection);
    if (status != AETHER_OK)
        return status;
    struct drmdrv *drm = &connection->drm;
    *actual = 0;
    const struct aether_queue_wait observed = {
        .queue = drm->queue,
        .sequence = aether_queue_sequence((void *)drm->mapping)};
    (void)drmdrv_poll(drm);
    if (drmdrv_event_count(drm) == 0) {
        if (!wait) {
            connection_put(connection);
            return AETHER_BUSY;
        }
        ulock_unlock(&connection->lock);
        int result = aether_wait_queues(&observed, 1, AETHER_WAIT_FOREVER);
        ulock_lock(&connection->lock);
        if (result != AETHER_OK && result != AETHER_BUSY) {
            connection_put(connection);
            return result;
        }
        (void)drmdrv_poll(drm);
        /* A wait can end for a reason that is not this: an answer to something
         * else, or a device that has gone. */
        if (drmdrv_event_count(drm) == 0) {
            connection_put(connection);
            return AETHER_BUSY;
        }
    }
    *actual = drmdrv_pack_events(drm, buffer, size);
    connection_put(connection);
    return AETHER_OK;
}

/* Gives up one name for a card, and the card itself when it was the last one.
 */
static int card_close(int descriptor) {
    struct drmdrv_card *card = card_of(descriptor);
    if (card == NULL)
        return AETHER_NOT_FOUND;
    struct drmdrv_connection *connection = card->connection;
    (void)uhashmap_remove(&cards, (uint32_t)descriptor);
    ufree(card);
    if (--connection->names == 0 && connection->users == 0)
        connection_release(connection);
    return AETHER_OK;
}

int drmdrv_card_close(int descriptor) {
    ulock_lock(&cards_lock);
    int status = card_close(descriptor);
    ulock_unlock(&cards_lock);
    return status;
}
