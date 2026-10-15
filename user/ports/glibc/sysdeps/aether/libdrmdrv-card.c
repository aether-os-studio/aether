#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <aether/string.h>
#include <drmdrv.h>
#include <drmioctl.h>

/* The card node, as a program that has one open reaches it.
 *
 * What a program holds when it has opened `/dev/dri/card0` is a file
 * descriptor, and everything it does afterwards is `ioctl` on that number. So
 * the thing that answers an ioctl has to be found *by* that number -- which is
 * what this is: a table from a descriptor to the connection behind it.
 *
 * The connection is made when it is first needed rather than when the node is
 * opened, and the difference is worth stating because it is the reason this is
 * small. On Linux, `open` on a card node runs the driver's `open` and sets up
 * everything a later ioctl uses; here, opening the node is a call to the POSIX
 * server that has nothing to do with graphics, and a program is free to open a
 * card and never ask it anything. Making the connection lazily means an
 * `open` that is never followed by an ioctl costs nothing, and it means there
 * is exactly one place -- here -- that has to know how a descriptor becomes a
 * connection.
 *
 * A connection outlives any one descriptor, because a descriptor is a name for
 * it and `dup` makes more: see `struct drmdrv_connection`. What closes it is
 * the last name going, and a program that never closes anything still gives it
 * up when it exits and every capability it held goes with it -- which is what
 * takes the screen away from a compositor that has stopped. On Linux that is
 * what closing the card does; here it is what the display session is for, since
 * the session is a capability and a program that has gone has given it up
 * whether or not it meant to. */

/* One connection to the display service, which is what a card node is.
 *
 * It is separate from the names it is reached by because those outnumber it:
 * a descriptor is a *name* for an open file, and `dup` is how a program gets a
 * second name for the same one. Two names are then two descriptors and one
 * card -- the outstanding flip is the device's and not the descriptor's, and an
 * event read off either is the same event. A connection is kept until the last
 * name for it is closed. */
struct drmdrv_connection {
    struct drmdrv_connection *next;
    unsigned int names;
    struct drmdrv drm;
};

struct drmdrv_card {
    int descriptor;
    /* Which card the descriptor names. It is here because the display service
     * is found by that number and not by the descriptor: the server publishes
     * /dev/dri/card<n> for the driver registered as `display/<n>`, and a
     * program that read the minor out of stat and a program that opened the
     * node by name have to arrive at the same display. The descriptor is the
     * key; this is what it means.
     *
     * It is the *card*, and not the minor the node was opened as, because the
     * two are not the same number for half the nodes there are: a descriptor
     * opened as `/dev/dri/renderD128` is the first card under its second name,
     * and what this holds is 0 -- see `card_number`, which is where the
     * renderer's minor is turned back into the card it belongs to. */
    uint32_t number;
    struct drmdrv_connection *connection;
};

/* Descriptor lookup is independent of how many nodes a renderer opens.
 * Connections stay at fixed addresses while the hash table grows. */
static struct uhashmap cards;
static struct drmdrv_connection *connections;

static void connection_release(struct drmdrv_connection *connection) {
    struct drmdrv_connection **link = &connections;
    while (*link != connection)
        link = &(*link)->next;
    *link = connection->next;
    drmdrv_close(&connection->drm);
    ufree(connection);
}

/* Which card a device node is a name for, from the number in the device the
 * program opened.
 *
 * A card is filed twice and the two names are one device: `/dev/dri/card<n>`
 * for a program that means to put pixels on the screen, and the render node
 * `/dev/dri/renderD<128+n>` -- same card, same display service behind it, no
 * claim on the display -- for a program that only means to draw through the
 * GPU. What tells the two apart is the minor, and the offset is Linux's:
 * a minor at or above the render base is a render node's, and the card is
 * what is left when it is taken off. See `AETHER_DRM_RENDER_BASE` in
 * `<aether/posix.h>`, and the server, which reads the same rule off the
 * devices it publishes.
 *
 * The translation has to happen here rather than at the node, because the
 * number below is not an index into anything until it is one: a descriptor
 * opened as `renderD128` carries the minor 128, and a table that took that
 * for a card number would look for `display/8` -- a name nothing answers --
 * and refuse every ioctl that arrives on the renderer's node. That is not a
 * corner: it is the node a client of Mesa's Wayland platform is handed, and
 * the node an EGL device is opened as, so the failure it produces is every
 * program that opens the renderer's node being unable to find out what driver
 * the card has, while the compositor on the display's node is untouched. */
static uint32_t card_number(uint32_t minor) {
    return minor >= AETHER_DRM_RENDER_BASE ? minor - AETHER_DRM_RENDER_BASE
                                           : minor;
}

/* The bootstrap the program was started with, which is how the display
 * service is found: see `aether_entry_bootstrap`. A program whose entry point
 * is not this system's -- anything built without this tree's start code -- has
 * none, and a card node cannot be reached from it at all. */
static int connect_card(struct drmdrv_card *card) {
    const struct aether_bootstrap *bootstrap = aether_entry_bootstrap();
    if (bootstrap == NULL || bootstrap->endpoint == 0)
        return AETHER_NOT_SUPPORTED;
    /* `display/<n>`, written out rather than formatted: there is no `printf`
     * in the freestanding build of this library, and the name is eight
     * characters and a digit. */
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
 * the original descriptor answers with.
 *
 * It is a second *entry* and not a rename, because both names stay live -- a
 * program that hands the copy to its event loop and goes on asking the
 * original is the ordinary case, and it is the one weston is. The count is
 * what keeps the connection for as long as either name is open. */
static void card_name(struct drmdrv_card *name, const struct drmdrv_card *card,
                      int descriptor) {
    *name = (struct drmdrv_card){.descriptor = descriptor,
                                 .number = card->number,
                                 .connection = card->connection};
    ++name->connection->names;
}

/* The machine's renderer, asked for through a card node. A descriptor that is
 * not a card is refused before the display service is reached, and so is one
 * whose card is on a device with no renderer -- the two are the same answer to
 * a caller and different answers to a reader, which is why the distinction
 * lives in the server and not here. */
int drmdrv_card_capset(int descriptor, struct drmdrv_renderer *info, void *blob,
                       size_t length, size_t *written) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_card *card;
    int status = card_acquire(descriptor, 0, &card);
    if (status != AETHER_OK)
        return status;
    return drmdrv_capset(&card->connection->drm, info, blob, length, written);
}

int drmdrv_card_parameter(int descriptor, uint32_t parameter, uint64_t *value) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_card *card;
    int status = card_acquire(descriptor, 0, &card);
    if (status != AETHER_OK)
        return status;
    return drmdrv_parameter(&card->connection->drm, parameter, value);
}

int drmdrv_card_connect(int descriptor, uint32_t number) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_card *card;
    return card_acquire(descriptor, number, &card);
}

/* The one entry point that matters: every ioctl a program makes on a card node
 * arrives here, and the connection is made on the first one.
 *
 * The answer is a negative `AETHER_*` code and not a negative errno, which is
 * a deliberate split of responsibility: what an errno number *is* differs
 * between the architectures this tree builds for, so the translation belongs
 * in the code that has an `<errno.h>` -- the port of libdrm, which is where
 * this is called from -- and not in the library, which is built freestanding
 * and would have to carry a table of numbers that are only right on one
 * machine. */
int drmdrv_card_ioctl(int descriptor, uint32_t number, unsigned long request,
                      void *argument) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_card *card;
    int status = card_acquire(descriptor, number, &card);
    if (status != AETHER_OK)
        return status;
    return drmdrv_ioctl(&card->connection->drm, request, argument);
}

int drmdrv_card_buffer_memory(int descriptor, uint32_t number, uint32_t handle,
                              aether_handle_t *memory, uint64_t *size) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_card *card;
    int status = card_acquire(descriptor, number, &card);
    if (status != AETHER_OK)
        return status;
    return drmdrv_buffer_memory(&card->connection->drm, handle, memory, size);
}

int drmdrv_card_buffer_import(int descriptor, uint32_t number,
                              aether_handle_t memory, uint64_t length,
                              uint32_t *handle) {
    if (descriptor < 0)
        return AETHER_INVALID;
    struct drmdrv_card *card;
    int status = card_acquire(descriptor, number, &card);
    if (status != AETHER_OK)
        return status;
    struct drmdrv_buffer buffer;
    int result =
        drmdrv_buffer_import(&card->connection->drm, memory, length, &buffer);
    if (result != AETHER_OK)
        return result;
    if (handle != NULL)
        *handle = buffer.handle;
    return AETHER_OK;
}

/* Tells the table that a descriptor the server has just copied names the same
 * card as the one it was copied from.
 *
 * The copy is a descriptor the server issued and this library did not, so the
 * server is the one that makes it and this is told about it after the fact;
 * what it has to record is that the new number names the card the old one
 * already names. Without that the copy is a descriptor nothing here recognizes,
 * and a program that watched the copy instead of the original -- which is what
 * every event loop does, since `wl_event_loop_add_fd` registers a copy -- would
 * be watching a card whose events never arrive. That is a compositor that
 * paints one frame and stops, which is the fault this whole arrangement exists
 * to not have.
 *
 * Called for every copy of every descriptor, most of which are not cards, so
 * `AETHER_NOT_FOUND` here is the ordinary answer rather than a fault and the
 * caller ignores it. */
int drmdrv_card_dup(int descriptor, int copy) {
    struct drmdrv_card *card = card_of(descriptor);
    if (card == NULL)
        return AETHER_NOT_FOUND;
    if (copy < 0)
        return AETHER_INVALID;
    if (copy == descriptor)
        return AETHER_OK;
    /* The copy may be a number that was a name for something else a moment
     * ago: descriptor numbers are reused, and the name that was here is one
     * the program has already given up -- which is why nothing has told this
     * table about it. Losing that name is what closing it would have done. */
    struct drmdrv_card *replaced = card_of(copy);
    if (replaced != NULL)
        (void)drmdrv_card_close(copy);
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

/* The events a card has finished, written out the way DRM writes them: what a
 * program reads off the descriptor it opened the card with. See `drmioctl.h`
 * for the shape, and for why it is copied here rather than included.
 *
 * As many whole records are written as fit in the room there is. A read with
 * room for less than one gets none and is told so by the length, which is the
 * honest answer for a device that speaks in records: half a record is not
 * something a reader could parse, and it has no way to ask for the rest of one
 * it has already been given the front of. */
static size_t pack_events(struct drmdrv *drm, void *buffer, size_t size) {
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

/* `mmap` on a card, which is a lookup and not a mapping.
 *
 * The long version is in `drmdrv.h`; the short one is that the offset the
 * caller is mapping at is where the pixels already are, so the answer is that
 * offset, and the only question worth asking is whether it names one of this
 * card's buffers. Answering `AETHER_NOT_FOUND` for a descriptor that is not a
 * card is deliberate and is what makes this usable as a first attempt: a libc
 * asks this before its own mapping code, and everything that is not a card
 * falls through to the code that handles it. */
int drmdrv_card_map(int descriptor, uint64_t offset, size_t size,
                    void **address) {
    struct drmdrv_card *card = card_of(descriptor);
    if (card == NULL)
        return AETHER_NOT_FOUND;
    if (!drmdrv_buffer_mapped(&card->connection->drm, (uintptr_t)offset, size))
        return AETHER_INVALID;
    if (address != NULL)
        *address = (void *)(uintptr_t)offset;
    return AETHER_OK;
}

bool drmdrv_card_mapped(uintptr_t address, size_t size) {
    for (struct drmdrv_connection *connection = connections; connection != NULL;
         connection = connection->next)
        if (drmdrv_buffer_mapped(&connection->drm, address, size))
            return true;
    return false;
}

int drmdrv_card_pending(int descriptor, bool *pending) {
    struct drmdrv_card *card = card_of(descriptor);
    if (card == NULL)
        return AETHER_NOT_FOUND;
    /* Asking the device is part of answering: an answer that arrived while the
     * program was elsewhere is on the connection's queue and has not been
     * turned into an event yet, so a caller that skipped this would be told
     * there is nothing to read until it read something. */
    (void)drmdrv_poll(&card->connection->drm);
    *pending = drmdrv_event_count(&card->connection->drm) != 0;
    return AETHER_OK;
}

int drmdrv_card_read(int descriptor, void *buffer, size_t size, bool wait,
                     size_t *actual) {
    struct drmdrv_card *card = card_of(descriptor);
    if (card == NULL)
        return AETHER_NOT_FOUND;
    *actual = 0;
    (void)drmdrv_poll(&card->connection->drm);
    if (drmdrv_event_count(&card->connection->drm) == 0) {
        if (!wait)
            return AETHER_BUSY;
        int result = drmdrv_wait(&card->connection->drm);
        if (result != AETHER_OK)
            return result;
        (void)drmdrv_poll(&card->connection->drm);
        /* A wait can end for a reason that is not this: an answer to something
         * else, or a device that has gone. Either way there is nothing to hand
         * over, and saying so is better than blocking again -- the caller is a
         * loop that will come back, and a read that waited for an event that
         * never comes is a compositor that has stopped drawing. */
        if (drmdrv_event_count(&card->connection->drm) == 0)
            return AETHER_BUSY;
    }
    *actual = pack_events(&card->connection->drm, buffer, size);
    return AETHER_OK;
}

/* Gives up one name for a card, and the card itself when it was the last one.
 *
 * Closing a descriptor closes a name and not a device: on Linux the copy `dup`
 * made keeps the open file alive after the original is closed, and a program
 * that hands the copy to its event loop and then closes the original is
 * ordinary -- weston does exactly that. So the connection is dropped when the
 * count of names for it reaches zero, which is the same rule the kernel keeps
 * for an open file description.
 *
 * Nothing depends on this having been called for a program that ends -- every
 * capability it held goes with it, as the note at the top says -- so what it is
 * here for is the programs that open and close in a loop, and the copies a
 * number being reused has to be taken back from. */
int drmdrv_card_close(int descriptor) {
    struct drmdrv_card *card = card_of(descriptor);
    if (card == NULL)
        return AETHER_NOT_FOUND;
    struct drmdrv_connection *connection = card->connection;
    (void)uhashmap_remove(&cards, (uint32_t)descriptor);
    ufree(card);
    if (connection->names > 1) {
        --connection->names;
        return AETHER_OK;
    }
    connection_release(connection);
    return AETHER_OK;
}
