#include "inputclient.h"

#include "nodes.h"
#include "sessions.h"

#include <aether/ambus.h>
#include <aether/input.h>
#include <aether/posix.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdatomic.h>

/* How many devices this client will take from the service. */
#define INPUT_DEVICE_LIMIT 16U

/* The minor number the first event node has, which is what a device's number is
 * counted from: `/dev/input/event0` is this number, and the device's index --
 * in the pool, in this client's tables, and in what the driver is told -- is
 * how far past it the node is. */
#define INPUT_EVENT_FIRST 64U

/* How long to wait before asking the bus again for a service that has not
 * registered yet. */
#define INPUT_RETRY_INTERVAL UINT64_C(1000000000)

/* How long a read's answer is waited for before its question is given up on. */
#define INPUT_ANSWER_TIMEOUT UINT64_C(1000000000)

/* How many answers can be waiting on the reply queue, and how many are taken in
 * one pass. */
#define INPUT_REPLY_QUEUE 8U
#define INPUT_ANSWERS_PER_PASS 8U

/* The cookies the answers are told apart by; each names its service. */
#define INPUT_LOOKUP_COOKIE UINT64_C(0x100)
#define INPUT_COUNT_COOKIE UINT64_C(0x200)
#define INPUT_DESCRIBE_COOKIE UINT64_C(0x10000)
#define INPUT_REMOTE_LIMIT 0x100U
/* Where the cookies made for reads begin, so that they cannot collide with
 * the three above however long the machine runs. */
#define INPUT_DRAIN_COOKIE_BASE (UINT64_C(1) << 32)

/* How often a device is drained while somebody is waiting to read it, and how
 * long that goes on after the last program asked whether it could read. */
#define INPUT_DRAIN_INTERVAL UINT64_C(2000000)
#define INPUT_DRAIN_KEEPALIVE UINT64_C(200000000)

/* How many events one drain asks for. */
#define INPUT_DRAIN_BYTES 4096U
#define INPUT_DRAIN_EVENTS                                                     \
    (INPUT_DRAIN_BYTES / sizeof(struct aether_input_event))

/* The services asked for devices: PS/2 is input/0, USB HID input/1. */
#define INPUT_SERVICE_LIMIT 4U
static const char *const input_services[INPUT_SERVICE_LIMIT] = {
    "input/0", "input/1", "input/2", "input/3"};

/* How often a ready service is asked again whether devices were added. */
#define INPUT_RECOUNT_INTERVAL UINT64_C(1000000000)

enum inputclient_phase {
    /* Nothing has been asked yet, and the clock is being waited on before the
       bus is asked again -- either because it has not been handed over or
       because the service is not running. */
    INPUT_IDLE,
    /* The bus has been asked for the service. */
    INPUT_RESOLVING,
    /* The service has been asked how many devices it has. */
    INPUT_COUNTING,
    /* Device `describing` has been asked to describe itself. */
    INPUT_DESCRIBING,
    /* Every device there is has been found and published. */
    INPUT_READY,
};

/* One device, as the service described it. */
struct input_device {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    /* Whether the node is there. */
    bool published;
    /* The service it came from, and its number there. */
    uint8_t source;
    uint32_t remote;
    struct aether_input_device description;
};

/* Devices are numbered by the pool and the number is the one their node is
 * published under, so the chunk is one: a larger chunk hands the ids out from
 * its back, and the first device found would be numbered last. */
static struct session_pool device_pool = {.live = NULL,
                                          .free = NULL,
                                          .table = NULL,
                                          .table_capacity = 0,
                                          .next_id = 0,
                                          .id_limit = INPUT_DEVICE_LIMIT,
                                          .element_size =
                                              sizeof(struct input_device),
                                          .chunk = 1U,
                                          .live_count = 0};

/* The device a number names, read under the pool's lock and handed back as the
 * room it is: no reference, for the reason the pool above gives. */
static const struct input_device *device_of(size_t index) {
    ulock_lock(&device_pool.lock);
    const struct input_device *device =
        (const struct input_device *)session_pool_find_locked(&device_pool,
                                                              index);
    ulock_unlock(&device_pool.lock);
    return device;
}

/* One input service, and how far the walk of its devices has got. */
struct input_source {
    aether_handle_t endpoint;
    enum inputclient_phase phase;
    uint32_t describing;
    uint32_t devices_wanted;
    uint64_t lookup_deadline;
    uint64_t recount_deadline;
};

static aether_handle_t bus;
static aether_handle_t queue;
static aether_handle_t reply;
static uintptr_t queue_mapping;
static uint32_t page_size;
static struct input_source sources[INPUT_SERVICE_LIMIT];

/* One read of one device, and its answer once it lands. */
enum input_read_state {
    INPUT_READ_NONE,
    INPUT_READ_OUT,
};

struct input_read {
    enum input_read_state state;
    /* Whether a program is waiting on this device, which is what keeps it
     * being drained. */
    bool stalled;
    /* The wire the question went out on, which is what the answer is matched
     * back to it by. */
    uint64_t wire;
    /* The device as this client numbers it, which is the slot's index. */
    uint32_t device;
    /* When the answer stops being worth waiting for. See
     * `INPUT_ANSWER_TIMEOUT`. */
    uint64_t deadline;
};

/* Devices are numbered by the pool and that number is the index here, so the
 * two are bounded by the same thing. */
static struct input_read reads[INPUT_DEVICE_LIMIT];

/* What this server has seen from a device, and how much of it is still here. */
#define INPUT_HISTORY_LIMIT 256U
struct input_history {
    struct aether_input_event events[INPUT_HISTORY_LIMIT];
    unsigned int head;
    uint64_t written;
};
static struct input_history histories[INPUT_DEVICE_LIMIT];

/* The codes the gap marker is made of. */
#define INPUT_EV_SYN 0U
#define INPUT_SYN_DROPPED 3U

static uint64_t now_ns(void) {
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    return now < 0 ? 0 : (uint64_t)now;
}

static uint64_t history_held(const struct input_history *history) {
    return history->written < INPUT_HISTORY_LIMIT
               ? history->written
               : (uint64_t)INPUT_HISTORY_LIMIT;
}

static void history_append(struct input_history *history,
                           const struct aether_input_event *events,
                           size_t count) {
    for (size_t index = 0; index < count; ++index) {
        history->events[history->head] = events[index];
        history->head = (history->head + 1U) % INPUT_HISTORY_LIMIT;
        ++history->written;
    }
}

/* Keeps what one answer from the driver brought, wherever it was going. */
static void history_kept(uint32_t id, aether_handle_t memory, size_t events) {
    if (memory == 0 || events == 0 || id >= INPUT_DEVICE_LIMIT)
        return;
    size_t bytes = events * sizeof(struct aether_input_event);
    size_t size = (bytes + page_size - 1U) & ~((size_t)page_size - 1U);
    int64_t window = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
    if (window < 0)
        return;
    history_append(&histories[id], (const void *)(uintptr_t)window, events);
    (void)aether_unmap(0, (uint64_t)window, size);
}

/* Serves one reader from what is kept, and moves its position past what it was
 * given. */
static size_t history_take(uint32_t id, uint64_t *position, uint8_t *bytes,
                           size_t count) {
    struct input_history *history = &histories[id];
    if (*position == POSIX_INPUT_POSITION_NEW) {
        /* A reader that has read nothing has read nothing *yet*: what it is
         * owed is what happens from here, and not the history of a device that
         * has been running since the boot. */
        *position = history->written;
        return 0;
    }
    if (*position > history->written)
        *position = history->written;
    size_t room = count / sizeof(struct aether_input_event);
    if (room == 0)
        return 0;
    struct aether_input_event *out = (void *)bytes;
    size_t written = 0;
    uint64_t oldest = history->written - history_held(history);
    if (*position < oldest) {
        uint64_t now = now_ns();
        out[written++] = (struct aether_input_event){
            .seconds = (int64_t)(now / UINT64_C(1000000000)),
            .microseconds =
                (int64_t)((now % UINT64_C(1000000000)) / UINT64_C(1000)),
            .type = INPUT_EV_SYN,
            .code = INPUT_SYN_DROPPED,
            .value = 0};
        *position = oldest;
    }
    while (written < room && *position < history->written) {
        uint64_t back = history->written - *position;
        unsigned int index =
            (unsigned int)((history->head + INPUT_HISTORY_LIMIT - back) %
                           INPUT_HISTORY_LIMIT);
        out[written++] = history->events[index];
        ++*position;
    }
    return written;
}

/* Whether any device has a read the server has to come back to. */
static bool read_busy(void) {
    for (uint32_t index = 0; index < INPUT_DEVICE_LIMIT; ++index)
        if (reads[index].state != INPUT_READ_NONE)
            return true;
    return false;
}

/* Which device the server's own drains have reached, so that they go round the
 * devices rather than always asking the first one -- and when the next one is
 * due, and how long to keep going after the last program asked. */
static uint32_t pending_next;
static uint64_t pending_deadline;
static uint64_t pending_wanted_until;

/* The queue and the channel answers come back on. */
static bool open_ends(void) {
    if (queue_mapping != 0)
        return true;
    int64_t handle = aether_queue_create(INPUT_REPLY_QUEUE);
    if (handle < 0)
        return false;
    queue = (aether_handle_t)handle;
    handle = aether_queue_map(queue, 0, 0);
    if (handle < 0)
        return false;
    queue_mapping = (uintptr_t)handle;
    handle = aether_channel_create(queue);
    if (handle < 0)
        return false;
    reply = (aether_handle_t)handle;
    return true;
}

/* A device's node, `input/event<n>`, which is the name a program opens it by.
 */
static void node_name(uint32_t index, char *name) {
    static const char prefix[] = "input/event";
    size_t at = 0;
    for (size_t step = 0; step < sizeof(prefix) - 1U; ++step)
        name[at++] = prefix[step];
    char digits[3];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + (int)(index % 10U));
        index /= 10U;
    } while (index != 0);
    while (count != 0)
        name[at++] = digits[--count];
    name[at] = 0;
}

/* The node, and the event that says it is there. */
static void publish(uint32_t index) {
    struct posix_device node = {.mode = 0020666U,
                                .device = AETHER_DEVICE_INPUT_EVENT(index),
                                .subsystem = "input"};
    node_name(index, node.name);
    (void)posix_nodes_devtmpfs_publish(&node);
}

/* What the service said a device is, taken out of the memory it made for the
 * answer. */
static int take_description(const struct aether_completion *completion,
                            aether_handle_t memory,
                            struct aether_input_device *description) {
    size_t wanted = sizeof(*description);
    if (completion->flags != AETHER_COMPLETION_MEMORY || memory == 0 ||
        completion->offset != 0 || completion->length != wanted)
        return AETHER_INVALID;
    size_t size = (wanted + page_size - 1U) & ~((size_t)page_size - 1U);
    int64_t window = aether_map_any(0, memory, 0, size, AETHER_PROT_READ);
    if (window < 0)
        return (int)window;
    memcpy(description, (const void *)(uintptr_t)window, wanted);
    return aether_unmap(0, (uint64_t)window, size);
}

/* Ask a service about its next undescribed device, or rest when none is. */
static int ask_next(uint32_t index) {
    struct input_source *source = &sources[index];
    if (source->describing >= source->devices_wanted ||
        source->describing >= INPUT_REMOTE_LIMIT) {
        source->phase = INPUT_READY;
        source->recount_deadline = now_ns() + INPUT_RECOUNT_INTERVAL;
        return AETHER_OK;
    }
    int result = aether_input_request(
        source->endpoint, reply, AETHER_INPUT_DESCRIBE, source->describing, 0,
        INPUT_DESCRIBE_COOKIE + index * INPUT_REMOTE_LIMIT +
            source->describing);
    if (result != AETHER_OK) {
        source->phase = INPUT_READY;
        return result;
    }
    source->phase = INPUT_DESCRIBING;
    return AETHER_OK;
}

/* An answer to the describe a service was asked about its next device. */
static void described(uint32_t index,
                      const struct aether_completion *completion,
                      aether_handle_t memory) {
    struct input_source *source = &sources[index];
    size_t id = 0;
    struct input_device *device = session_pool_acquire(&device_pool, &id);
    if (device == NULL) {
        source->phase = INPUT_READY;
        return;
    }
    if (take_description(completion, memory, &device->description) !=
        AETHER_OK) {
        session_pool_release(&device_pool, device);
        source->phase = INPUT_READY;
        return;
    }
    device->source = (uint8_t)index;
    device->remote = source->describing;
    device->published = true;
    publish((uint32_t)id);
    ++source->describing;
    (void)ask_next(index);
}

/* A read of the service's, answered. */
static void read_answered(struct input_read *read,
                          const struct aether_completion *completion,
                          aether_handle_t memory) {
    history_kept(read->device, memory,
                 (size_t)completion->length /
                     sizeof(struct aether_input_event));
    if (memory != 0)
        (void)aether_destroy_handle(memory);
}

/* An answer arrived, and what it is decides what happens to it. */
static void answered(const struct aether_completion *completion,
                     aether_handle_t memory) {
    struct aether_input_control control;
    if (aether_input_decode(completion, &control) != AETHER_OK) {
        if (memory != 0)
            (void)aether_destroy_handle(memory);
        return;
    }
    if (completion->cookie >= INPUT_COUNT_COOKIE &&
        completion->cookie < INPUT_COUNT_COOKIE + INPUT_SERVICE_LIMIT) {
        uint32_t index = (uint32_t)(completion->cookie - INPUT_COUNT_COOKIE);
        struct input_source *source = &sources[index];
        if (memory != 0)
            (void)aether_destroy_handle(memory);
        if (source->phase != INPUT_COUNTING)
            return;
        /* Devices only ever join a service, so the walk resumes. */
        uint32_t wanted =
            control.status == AETHER_OK ? (uint32_t)control.length : 0U;
        source->devices_wanted =
            wanted > source->describing ? wanted : source->describing;
        (void)ask_next(index);
        return;
    }
    if (completion->cookie >= INPUT_DESCRIBE_COOKIE &&
        completion->cookie <
            INPUT_DESCRIBE_COOKIE + INPUT_SERVICE_LIMIT * INPUT_REMOTE_LIMIT) {
        uint64_t offset = completion->cookie - INPUT_DESCRIBE_COOKIE;
        uint32_t index = (uint32_t)(offset / INPUT_REMOTE_LIMIT);
        struct input_source *source = &sources[index];
        if (source->phase != INPUT_DESCRIBING ||
            offset % INPUT_REMOTE_LIMIT != source->describing ||
            control.status != AETHER_OK) {
            if (memory != 0)
                (void)aether_destroy_handle(memory);
            if (source->phase == INPUT_DESCRIBING)
                source->phase = INPUT_READY;
            return;
        }
        described(index, completion, memory);
        return;
    }
    for (uint32_t index = 0; index < INPUT_DEVICE_LIMIT; ++index) {
        struct input_read *read = &reads[index];
        const struct input_device *device = device_of(index);
        if (read->state != INPUT_READ_OUT || read->wire != completion->cookie ||
            device == NULL || device->remote != control.device)
            continue;
        /* The only read this client puts to the driver is its own, so an answer
         * that matches a slot is a drain and nothing else. */
        if (control.status == AETHER_OK)
            read_answered(read, completion, memory);
        else if (memory != 0)
            (void)aether_destroy_handle(memory);
        read->state = INPUT_READ_NONE;
        read->stalled = false;
        return;
    }
    if (memory != 0)
        (void)aether_destroy_handle(memory);
}

bool posix_inputclient_watching(void) { return queue_mapping != 0; }

void posix_inputclient_observe(struct aether_queue_wait *wait) {
    if (queue_mapping == 0) {
        *wait = (struct aether_queue_wait){0, 0};
        return;
    }
    const struct aether_queue_header *header =
        (const struct aether_queue_header *)queue_mapping;
    *wait = (struct aether_queue_wait){queue, aether_queue_sequence(header)};
}

bool posix_inputclient_owns(uint64_t device) {
    if (AETHER_DEVICE_MAJOR(device) != AETHER_MAJOR_INPUT)
        return false;
    uint32_t minor = AETHER_DEVICE_MINOR(device);
    if (minor < 64U)
        return false;
    const struct input_device *found = device_of((size_t)(minor - 64U));
    return found != NULL && found->published;
}

/* Whether a device has anything to hand over, as of the last time it was asked,
 * and a note that somebody is waiting to be told. */
bool posix_inputclient_ready(uint64_t device, uint64_t position, int *ready) {
    if (!posix_inputclient_owns(device))
        return false;
    uint32_t id = (uint32_t)(AETHER_DEVICE_MINOR(device) - INPUT_EVENT_FIRST);
    if (id >= INPUT_DEVICE_LIMIT)
        return false;
    /* What this reader has not seen, which is a question the server can answer
     * itself: the events are kept here, and a position is where a reader is in
     * them. */
    *ready = position != POSIX_INPUT_POSITION_NEW &&
             position < histories[id].written;
    /* And this is what keeps the device being drained: a program that is
     * waiting to be told it can read is not reading, so the events have to be
     * fetched on its behalf until it asks again. */
    pending_wanted_until = now_ns() + INPUT_DRAIN_KEEPALIVE;
    return true;
}

bool posix_inputclient_position(uint64_t device, uint64_t *position) {
    if (!posix_inputclient_owns(device))
        return false;
    uint32_t id = (uint32_t)(AETHER_DEVICE_MINOR(device) - INPUT_EVENT_FIRST);
    if (id >= INPUT_DEVICE_LIMIT)
        return false;
    /* The moment of the open, which is where a reader that has just opened the
     * node starts: what it is owed is what happens from here, and a device that
     * has been producing events since the boot is not something a program that
     * opened it a moment ago has any business being handed. */
    *position = histories[id].written;
    return true;
}

bool posix_inputclient_pending(uint64_t device) {
    /* Whether *this* device's read is one the server has to come back to, and
     * not whether any device's is. */
    if (!posix_inputclient_owns(device))
        return false;
    uint32_t id = (uint32_t)(AETHER_DEVICE_MINOR(device) - INPUT_EVENT_FIRST);
    if (id >= INPUT_DEVICE_LIMIT)
        return false;
    /* Out is a fetch in flight; stalled is a program waiting for one. */
    return reads[id].state == INPUT_READ_OUT || reads[id].stalled;
}

/* Fetch the next device's events, when there is a device to fetch from and
 * somebody waiting to be told it has some. */
static bool any_waiting(void);

static void drain_devices(void) {
    if (read_busy())
        return;
    if (device_pool.live_count == 0)
        return;
    uint64_t now = now_ns();
    if (now < pending_deadline)
        return;
    /* Two reasons to go on fetching, and they are different lengths of time. */
    if (!any_waiting() && now >= pending_wanted_until)
        return;
    pending_deadline = now + INPUT_DRAIN_INTERVAL;
    /* Ids can have holes once a service goes, so the next live one is found. */
    const struct input_device *device = NULL;
    uint32_t id = 0;
    for (uint32_t step = 0; step < INPUT_DEVICE_LIMIT && device == NULL;
         ++step) {
        id = (pending_next + step) % INPUT_DEVICE_LIMIT;
        device = device_of(id);
        if (device != NULL &&
            (!device->published || sources[device->source].endpoint == 0))
            device = NULL;
    }
    if (device == NULL)
        return;
    pending_next = id + 1U;
    struct input_read *read = &reads[id];
    read->device = id;
    read->wire = INPUT_DRAIN_COOKIE_BASE + id;
    int result = aether_input_request(sources[device->source].endpoint, reply,
                                      AETHER_INPUT_READ, device->remote,
                                      INPUT_DRAIN_EVENTS, read->wire);
    if (result != AETHER_OK)
        return;
    read->state = INPUT_READ_OUT;
    read->deadline = now + INPUT_ANSWER_TIMEOUT;
}

/* Whether any device has a program waiting on it. */
static bool any_waiting(void) {
    for (uint32_t index = 0; index < INPUT_DEVICE_LIMIT; ++index)
        if (reads[index].stalled)
            return true;
    return false;
}

/* A service is gone: the devices it described are let go of, and the walk
 * starts again for a service that comes back. */
static void service_lost(uint32_t index) {
    for (uint32_t id = 0; id < INPUT_DEVICE_LIMIT; ++id) {
        ulock_lock(&device_pool.lock);
        struct input_device *device =
            (struct input_device *)session_pool_find_locked(&device_pool, id);
        ulock_unlock(&device_pool.lock);
        if (device == NULL || device->source != index)
            continue;
        session_pool_release(&device_pool, device);
        reads[id] = (struct input_read){0};
        char name[16];
        node_name(id, name);
        posix_nodes_devtmpfs_unpublish(name);
    }
    struct input_source *source = &sources[index];
    (void)aether_destroy_handle(source->endpoint);
    /* Asked about on the interval, not at once: the bus goes on naming the
     * service until its next sweep reads the name as unanswered. */
    *source = (struct input_source){.phase = INPUT_IDLE,
                                    .lookup_deadline =
                                        now_ns() + INPUT_RETRY_INTERVAL};
    const char message[] = "input: the input service is gone";
    (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1);
}

/* Ask the service about the devices, or ask it again about the one being asked
 * about. */
int posix_inputclient_start(aether_handle_t endpoint_handle, uint32_t page) {
    bus = endpoint_handle;
    page_size = page;
    if (bus == 0 || queue_mapping == 0) {
        if (!open_ends())
            return AETHER_LIMIT;
    }
    uint64_t now = now_ns();
    for (uint32_t index = 0; index < INPUT_SERVICE_LIMIT; ++index) {
        struct input_source *source = &sources[index];
        /* The service that described these devices is gone: nothing that came
         * from it is a device any more. */
        if (source->endpoint != 0 &&
            aether_channel_status(source->endpoint) != AETHER_OK)
            service_lost(index);
    }
    /* A question whose answer never came is given up on here, and the device it
     * was about is left as though nothing had been asked. */
    for (uint32_t index = 0; index < INPUT_DEVICE_LIMIT; ++index) {
        struct input_read *read = &reads[index];
        if (read->state != INPUT_READ_OUT || now < read->deadline)
            continue;
        read->state = INPUT_READ_NONE;
        read->stalled = false;
    }
    drain_devices();
    for (uint32_t index = 0; index < INPUT_SERVICE_LIMIT; ++index) {
        struct input_source *source = &sources[index];
        if (source->phase == INPUT_READY && now >= source->recount_deadline) {
            /* Hotplugged devices are found by asking for the count again. */
            source->recount_deadline = now + INPUT_RECOUNT_INTERVAL;
            if (aether_input_request(source->endpoint, reply,
                                     AETHER_INPUT_COUNT, 0, 0,
                                     INPUT_COUNT_COOKIE + index) == AETHER_OK)
                source->phase = INPUT_COUNTING;
            continue;
        }
        if (source->phase != INPUT_IDLE || now < source->lookup_deadline)
            continue;
        source->lookup_deadline = now + INPUT_RETRY_INTERVAL;
        int result = ambus_lookup(bus, reply, input_services[index],
                                  INPUT_LOOKUP_COOKIE + index);
        if (result != AETHER_OK)
            return result;
        source->phase = INPUT_RESOLVING;
    }
    return AETHER_OK;
}

bool posix_inputclient_poll(void) {
    if (queue_mapping == 0)
        return false;
    bool work = false;
    for (size_t pass = 0; pass < INPUT_ANSWERS_PER_PASS; ++pass) {
        struct aether_completion completion;
        aether_handle_t memory;
        int result = aether_queue_receive(
            queue, (const struct aether_queue_header *)queue_mapping,
            &completion, &memory);
        if (result != AETHER_OK)
            break;
        work = true;
        /* The lookup's answer is the one that carries a channel: what the bus
         * names is the service, and the channel to it is what every request
         * afterwards goes out on. */
        uint32_t index = (uint32_t)(completion.cookie - INPUT_LOOKUP_COOKIE);
        if (completion.cookie >= INPUT_LOOKUP_COOKIE &&
            index < INPUT_SERVICE_LIMIT &&
            sources[index].phase == INPUT_RESOLVING) {
            struct input_source *source = &sources[index];
            struct ambus_control control;
            if (memory != 0 && completion.flags == AETHER_COMPLETION_CHANNEL &&
                ambus_decode(&completion, &control) == AETHER_OK &&
                control.operation == AMBUS_LOOKUP &&
                control.status == AETHER_OK &&
                aether_channel_status(memory) == AETHER_OK) {
                source->endpoint = memory;
                int asked = aether_input_request(source->endpoint, reply,
                                                 AETHER_INPUT_COUNT, 0, 0,
                                                 INPUT_COUNT_COOKIE + index);
                source->phase =
                    asked == AETHER_OK ? INPUT_COUNTING : INPUT_IDLE;
                continue;
            }
            /* Nothing answers to that name yet, so the walk stays where it is:
             * a driver that registers later is still found, and a machine with
             * no keyboard pays one message per interval. A name the bus still
             * names whose service has stopped answering is the same thing. */
            if (memory != 0)
                (void)aether_destroy_handle(memory);
            source->phase = INPUT_IDLE;
            continue;
        }
        answered(&completion, memory);
    }
    return work;
}

/* What a device is, copied into the room a program gave for it, and how much of
 * that room was used. */
static size_t copy_text(char *answer, size_t room, const char *text) {
    size_t used = 0;
    while (used + 1U < room && text[used] != 0) {
        answer[used] = text[used];
        ++used;
    }
    if (room != 0)
        answer[used] = 0;
    return room != 0 ? used + 1U : 0;
}

/* A device's capabilities as whole bytes: the bitmaps are words here and the
 * program asked for bytes, which is the same bytes in the same order on every
 * machine this tree builds for -- a word is little-endian and so is the
 * program's read of it. */
static size_t copy_bits(uint8_t *answer, size_t room, const uint32_t *bits,
                        size_t words) {
    size_t have = words * sizeof(*bits);
    size_t used = room < have ? room : have;
    memset(answer, 0, room);
    memcpy(answer, bits, used);
    return room;
}

/* Which bitmap a type's codes are in, and how wide it is, or NULL for a number
 * that is not a type with a bitmap at all. */
static const uint32_t *bitmap_of(const struct aether_input_device *description,
                                 uint32_t type, size_t *words) {
    switch (type) {
    case AETHER_INPUT_EV_KEY:
        *words = AETHER_INPUT_WORDS(AETHER_INPUT_KEY_BITS);
        return description->keybits;
    case AETHER_INPUT_EV_REL:
        *words = AETHER_INPUT_WORDS(AETHER_INPUT_REL_BITS);
        return description->relbits;
    case AETHER_INPUT_EV_ABS:
        *words = AETHER_INPUT_WORDS(AETHER_INPUT_ABS_BITS);
        return description->absbits;
    case AETHER_INPUT_EV_MSC:
        *words = AETHER_INPUT_WORDS(AETHER_INPUT_MSC_BITS);
        return description->mscbits;
    case AETHER_INPUT_EV_SW:
        *words = AETHER_INPUT_WORDS(AETHER_INPUT_SW_BITS);
        return description->swbits;
    case AETHER_INPUT_EV_LED:
        *words = AETHER_INPUT_WORDS(AETHER_INPUT_LED_BITS);
        return description->ledbits;
    case AETHER_INPUT_EV_SND:
        *words = AETHER_INPUT_WORDS(AETHER_INPUT_SND_BITS);
        return description->sndbits;
    case AETHER_INPUT_EV_FF:
        *words = AETHER_INPUT_WORDS(AETHER_INPUT_FF_BITS);
        return description->ffbits;
    default:
        /* The repeat settings, which are not a bitmap of codes a device can
         * report but two numbers about how it repeats -- and the numbers above
         * the types, which are not a type at all. */
        return NULL;
    }
}

/* The description a device number names, or NULL for one this client did not
 * publish. */
static const struct aether_input_device *described_device(uint64_t device) {
    const struct input_device *found =
        device_of((size_t)(AETHER_DEVICE_MINOR(device) - 64U));
    if (found == NULL || !found->published)
        return NULL;
    return &found->description;
}

const uint32_t *posix_inputclient_bits(uint64_t device, uint32_t type,
                                       size_t *words) {
    *words = 0;
    const struct aether_input_device *found = described_device(device);
    if (found == NULL)
        return NULL;
    if (type == AETHER_INPUT_EV_SYN) {
        *words = AETHER_INPUT_WORDS(AETHER_INPUT_EV_BITS);
        return found->evbits;
    }
    if (type == POSIX_INPUT_PROPERTIES) {
        *words = AETHER_INPUT_WORDS(AETHER_INPUT_PROP_BITS);
        return found->propbits;
    }
    return bitmap_of(found, type, words);
}

int posix_inputclient_ioctl(uint64_t device, uint64_t request, uint8_t *answer,
                            size_t room, size_t *actual) {
    *actual = 0;
    if (!posix_inputclient_owns(device))
        return AETHER_POSIX_NO_DEVICE;
    uint32_t type = (uint32_t)((request >> AETHER_INPUT_IOCTL_TYPE_SHIFT) &
                               AETHER_INPUT_IOCTL_NUMBER_MASK);
    if (type != AETHER_INPUT_IOCTL_TYPE)
        return AETHER_POSIX_NOT_TERMINAL;
    uint32_t number = (uint32_t)((request >> AETHER_INPUT_IOCTL_NUMBER_SHIFT) &
                                 AETHER_INPUT_IOCTL_NUMBER_MASK);
    const struct input_device *found =
        device_of((size_t)(AETHER_DEVICE_MINOR(device) - 64U));
    if (found == NULL || !found->published)
        return AETHER_POSIX_NO_DEVICE;
    const struct aether_input_device *described = &found->description;
    switch (number) {
    case AETHER_INPUT_IOCTL_VERSION: {
        if (room < sizeof(int32_t))
            return AETHER_INVALID;
        int32_t version = (int32_t)AETHER_INPUT_IOCTL_EVDEV_VERSION;
        memcpy(answer, &version, sizeof(version));
        *actual = sizeof(version);
        return AETHER_OK;
    }
    case AETHER_INPUT_IOCTL_ID: {
        /* evdev's own `struct input_id`: the bus, the vendor, the product and
         * the revision, four sixteen-bit numbers in that order. */
        if (room < 8U)
            return AETHER_INVALID;
        uint16_t identifiers[4] = {described->bustype, described->vendor,
                                   described->product, described->revision};
        memcpy(answer, identifiers, sizeof(identifiers));
        *actual = sizeof(identifiers);
        return AETHER_OK;
    }
    case AETHER_INPUT_IOCTL_NAME:
        *actual = copy_text((char *)answer, room, described->name);
        return AETHER_OK;
    case AETHER_INPUT_IOCTL_PHYS:
    case AETHER_INPUT_IOCTL_UNIQ: {
        const char *text = number == AETHER_INPUT_IOCTL_PHYS ? described->phys
                                                             : described->uniq;
        /* A device that did not say where it is or what it is called is a
         * device with no answer, and the kernel says so with this rather than
         * with an empty string -- a program can tell "no serial number" from "a
         * serial number that is empty", and only one of those is a thing that
         * exists. */
        if (text[0] == 0)
            return AETHER_NOT_FOUND;
        *actual = copy_text((char *)answer, room, text);
        return AETHER_OK;
    }
    case AETHER_INPUT_IOCTL_PROPERTIES:
        /* The kernel's notes a capability cannot say: that a touchpad is not a
         * mouse, that a touchscreen is direct. */
        *actual = copy_bits(answer, room, described->propbits,
                            AETHER_INPUT_WORDS(AETHER_INPUT_PROP_BITS));
        return AETHER_OK;
    case AETHER_INPUT_IOCTL_MT_SLOTS: {
        /* The caller names the axis in the first word; no contact is held. */
        if (room < sizeof(int32_t))
            return AETHER_INVALID;
        int32_t code;
        memcpy(&code, answer, sizeof(code));
        int32_t rest = code == 0x39 ? -1 : 0;
        for (size_t at = sizeof(code); at + sizeof(rest) <= room;
             at += sizeof(rest))
            memcpy(answer + at, &rest, sizeof(rest));
        *actual = room;
        return AETHER_OK;
    }
    case AETHER_INPUT_IOCTL_KEY_STATE:
    case AETHER_INPUT_IOCTL_LED_STATE:
    case AETHER_INPUT_IOCTL_SND_STATE:
    case AETHER_INPUT_IOCTL_SW_STATE:
        /* What a device controls rather than what it reports, which a program
         * reads once when it opens one: the keys that are being held down, the
         * lights that are on. */
        memset(answer, 0, room);
        *actual = room;
        return AETHER_OK;
    default:
        break;
    }
    if (number >= AETHER_INPUT_IOCTL_BIT_BASE &&
        number < AETHER_INPUT_IOCTL_BIT_BASE + AETHER_INPUT_IOCTL_TYPE_LIMIT) {
        uint32_t asked = number - AETHER_INPUT_IOCTL_BIT_BASE;
        size_t words = 0;
        const uint32_t *bits;
        if (asked == AETHER_INPUT_EV_SYN) {
            /* Asking about type zero is the question "what kinds of event can
             * this device report at all", and the answer is the one bitmap that
             * is not a kind's codes but the list of kinds. */
            words = AETHER_INPUT_WORDS(AETHER_INPUT_EV_BITS);
            bits = described->evbits;
        } else {
            bits = bitmap_of(described, asked, &words);
            /* A number in this range that is not a kind with a bitmap -- the
             * repeat settings, or one past the last kind -- is a malformed
             * question rather than a kind the device does not have. */
            if (bits == NULL)
                return AETHER_INVALID;
        }
        *actual = copy_bits(answer, room, bits, words);
        return AETHER_OK;
    }
    if (number >= AETHER_INPUT_IOCTL_ABS_BASE &&
        number < AETHER_INPUT_IOCTL_ABS_BASE + AETHER_INPUT_ABS_BITS) {
        /* EVIOCGABS: the range the driver gave for an axis it has. */
        uint32_t axis = number - AETHER_INPUT_IOCTL_ABS_BASE;
        if ((described->absbits[axis / 32U] & (1U << (axis % 32U))) == 0)
            return AETHER_INVALID;
        size_t used = room < sizeof(described->abs[axis])
                          ? room
                          : sizeof(described->abs[axis]);
        memcpy(answer, &described->abs[axis], used);
        *actual = used;
        return AETHER_OK;
    }
    /* Everything else -- the repeat settings, the key codes a device maps, and
     * the requests that would tell a device to do something rather than ask it
     * what it is -- is a question this device cannot be asked. */
    return AETHER_POSIX_NOT_TERMINAL;
}

int posix_inputclient_read(uint64_t device, bool wait, uint64_t *position,
                           uint8_t *bytes, size_t count, size_t *actual) {
    *actual = 0;
    if (!posix_inputclient_owns(device))
        return AETHER_POSIX_NO_DEVICE;
    uint32_t id = (uint32_t)(AETHER_DEVICE_MINOR(device) - INPUT_EVENT_FIRST);
    if (id >= INPUT_DEVICE_LIMIT)
        return AETHER_POSIX_NO_DEVICE;
    /* A caller whose buffer holds no whole event is owed an answer, and it is
     * the one thing here that can be answered without asking anybody: there is
     * nothing the driver could put in a buffer that size. */
    if (count < sizeof(struct aether_input_event))
        return AETHER_OK;
    struct input_read *read = &reads[id];
    /* What this reader has not seen. */
    size_t events = history_take(id, position, bytes, count);
    if (events != 0) {
        read->stalled = false;
        *actual = events * sizeof(struct aether_input_event);
        return AETHER_OK;
    }
    /* Nothing has happened for this reader since it last looked. */
    if (!wait)
        return AETHER_POSIX_WOULD_BLOCK;
    read->stalled = true;
    return AETHER_BUSY;
}
