#include <aether/ambus.h>
#include <aether/string.h>
#include <aether/boot.h>
#include <aether/hashmap.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <stdbool.h>

#define RESPONSE_TIMEOUT INT64_C(1000000000)

extern void *memcpy(void *destination, const void *source, size_t length);

/* A name the bus knows and the channel that answers to it. Two names whose
 * keys agree share a chain, so nothing here has a size of its own. */
struct registration {
    char name[AMBUS_NAME_SIZE];
    aether_handle_t channel;
    uint64_t scope;
    uint64_t owner;
    bool ready;
    struct registration *same_hash;
};

struct response {
    aether_handle_t recipient;
    struct aether_message message;
    int64_t deadline;
    struct registration *registration;
};

/* A watcher is a channel a program left with the bus, and the prefix it asked
 * about: every registration under that prefix is announced on the channel. */
struct watcher {
    char prefix[AMBUS_NAME_SIZE];
    uint64_t scope;
    aether_handle_t channel;
};

/* The names, and the responses and watchers in flight: each grows as the
 * programs that ask for it arrive, so no fixed number bounds the machine. */
static struct uhashmap registry;
static struct response *responses;
static size_t response_count;
static size_t response_capacity;
static struct watcher *watchers;
static size_t watcher_count;
static size_t watcher_capacity;

static int names_equal(const char *first, const char *second) {
    while (*first != 0 && *first == *second) {
        ++first;
        ++second;
    }
    return *first == *second;
}

/* Whether `name` begins with `prefix`, which is what a watcher asked about. */
static bool name_begins(const char *name, const char *prefix) {
    while (*prefix != 0) {
        if (*name++ != *prefix++)
            return false;
    }
    return true;
}

static bool user_route_owner(const char *name, uint32_t uid) {
    if (!name_begins(name, AMBUS_USER_PREFIX))
        return true;
    name += sizeof(AMBUS_USER_PREFIX) - 1;
    if (*name < '0' || *name > '9' || (*name == '0' && name[1] != '/'))
        return false;
    uint64_t owner = 0;
    do {
        owner = owner * 10 + (uint64_t)(*name++ - '0');
        if (owner >= AETHER_ID_UNCHANGED)
            return false;
    } while (*name >= '0' && *name <= '9');
    return *name == '/' && name[1] && owner == uid;
}

static int name_compare(const char *first, const char *second) {
    while (*first != 0 && *first == *second) {
        ++first;
        ++second;
    }
    return (unsigned char)*first - (unsigned char)*second;
}

static struct registration *
next_registration(const struct ambus_control *control, uint64_t scope) {
    char prefix[AMBUS_NAME_SIZE] = {0};
    memcpy(prefix, control->name, control->prefix_length);
    struct registration *found = NULL;
    for (size_t i = 0; i < registry.capacity; ++i) {
        if (registry.entries[i].value == NULL)
            continue;
        for (struct registration *entry = registry.entries[i].value;
             entry != NULL; entry = entry->same_hash)
            if (entry->scope == scope && entry->ready &&
                name_begins(entry->name, prefix) &&
                name_compare(entry->name, control->name) > 0 &&
                (found == NULL || name_compare(entry->name, found->name) < 0) &&
                aether_channel_status(entry->channel) == AETHER_OK)
                found = entry;
    }
    return found;
}

/* FNV-1a over the name, folded with the scope so the two differ as keys. */
static uint64_t registry_key(const char *name, uint64_t scope) {
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (const char *cursor = name; *cursor != 0; ++cursor)
        hash =
            (hash ^ (uint64_t)(unsigned char)*cursor) * UINT64_C(0x100000001b3);
    return hash ^ (scope * UINT64_C(0x9e3779b97f4a7c15));
}

/* The registrations sharing a key, most recent first. */
static struct registration *chain(const char *name, uint64_t scope) {
    return (struct registration *)uhashmap_get(&registry,
                                               registry_key(name, scope));
}

static struct registration *find_registration(const char *name,
                                              uint64_t scope) {
    for (struct registration *entry = chain(name, scope); entry != NULL;
         entry = entry->same_hash) {
        if (entry->scope == scope && names_equal(name, entry->name))
            return entry;
    }
    return NULL;
}

/* A name nothing answers to yet, or null when there is no memory for one. */
static struct registration *add_registration(const char *name, uint64_t scope) {
    struct registration *entry = umalloc(sizeof(*entry));
    if (entry == NULL)
        return NULL;
    uint64_t key = registry_key(name, scope);
    *entry =
        (struct registration){.scope = scope, .same_hash = chain(name, scope)};
    memcpy(entry->name, name, sizeof(entry->name));
    if (!uhashmap_put(&registry, key, entry)) {
        ufree(entry);
        return NULL;
    }
    return entry;
}

/* Keep lifecycle events in order even if the activator's queue fills.
 * A consumer can retry a lookup miss, so demands need no retained entry. */
struct notification {
    struct notification *next;
    struct aether_message message;
};
static struct notification *first_notice, **notice_tail = &first_notice;

static void flush_notices(void) {
    struct registration *bus =
        find_registration(AMBUS_ACTIVATOR, AMBUS_MANAGEMENT_TAG);
    while (first_notice) {
        struct notification *entry = first_notice;
        if (bus && bus->ready &&
            aether_channel_send(bus->channel, &entry->message) == AETHER_BUSY)
            break;
        first_notice = entry->next;
        ufree(entry);
    }
    if (!first_notice)
        notice_tail = &first_notice;
}

static void activate(uint32_t operation, const char *name, uint64_t owner,
                     int status) {
    struct registration *bus =
        find_registration(AMBUS_ACTIVATOR, AMBUS_MANAGEMENT_TAG);
    if (!bus || !bus->ready)
        return;
    struct ambus_control control = {
        .version = AMBUS_VERSION, .operation = operation, .status = status};
    memcpy(control.name, name, sizeof(control.name));
    struct aether_message message = {.cookie = owner,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    if (!first_notice &&
        aether_channel_send(bus->channel, &message) != AETHER_BUSY)
        return;
    if (operation == AMBUS_DEMAND)
        return;
    struct notification *entry = umalloc(sizeof(*entry));
    if (entry) {
        *entry = (struct notification){.message = message};
        *notice_tail = entry;
        notice_tail = &entry->next;
    }
}

/* Take a name out of the registry, and let go of the channel it named. */
static void drop_registration(struct registration *entry) {
    if (entry->ready && entry->scope == AMBUS_PUBLIC_TAG)
        activate(AMBUS_NOTICE, entry->name, entry->owner, AETHER_CLOSED);
    for (size_t index = 0; index < response_count; ++index)
        if (responses[index].registration == entry)
            responses[index].registration = NULL;
    uint64_t key = registry_key(entry->name, entry->scope);
    struct registration *head = chain(entry->name, entry->scope);
    if (head == entry) {
        if (entry->same_hash != NULL)
            (void)uhashmap_put(&registry, key, entry->same_hash);
        else
            (void)uhashmap_remove(&registry, key);
    } else {
        while (head != NULL && head->same_hash != entry)
            head = head->same_hash;
        if (head != NULL)
            head->same_hash = entry->same_hash;
    }
    if (entry->channel != 0)
        (void)aether_destroy_handle(entry->channel);
    ufree(entry);
}

/* Tell every watcher a name changed, and let go of the ones that are gone. */
static void announce(const char *name, uint64_t scope) {
    struct ambus_control control = {.version = AMBUS_VERSION,
                                    .operation = AMBUS_NOTICE,
                                    .status = AETHER_OK};
    memcpy(control.name, name, sizeof(control.name));
    struct aether_message message = {.control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    for (size_t index = 0; index < watcher_count;) {
        if (scope == watchers[index].scope &&
            name_begins(name, watchers[index].prefix) &&
            aether_channel_send(watchers[index].channel, &message) ==
                AETHER_CLOSED) {
            (void)aether_destroy_handle(watchers[index].channel);
            watchers[index] = watchers[--watcher_count];
            continue;
        }
        ++index;
    }
}

/* Room for another subscription, or the one `channel` already holds. Several
 * programs may wait on the same prefix, so each subscription is its own. */
static struct watcher *watcher_slot(const char *prefix, aether_handle_t channel,
                                    uint64_t scope) {
    for (size_t index = 0; index < watcher_count; ++index) {
        if (scope == watchers[index].scope &&
            names_equal(prefix, watchers[index].prefix) &&
            watchers[index].channel == channel)
            return &watchers[index];
    }
    if (watcher_count == watcher_capacity) {
        if (watcher_capacity > SIZE_MAX / 2 / sizeof(*watchers))
            return NULL;
        size_t capacity = watcher_capacity != 0 ? watcher_capacity * 2 : 8;
        struct watcher *grown = urealloc(watchers, capacity * sizeof(*grown));
        if (grown == NULL)
            return NULL;
        watchers = grown;
        watcher_capacity = capacity;
    }
    struct watcher *slot = &watchers[watcher_count++];
    *slot = (struct watcher){.scope = scope};
    return slot;
}

/* A response's room: one that is free, or a new one when all are busy. */
static struct response *free_response(void) {
    for (size_t index = 0; index < response_count; ++index) {
        if (responses[index].recipient == 0)
            return &responses[index];
    }
    if (response_count == response_capacity) {
        if (response_capacity > SIZE_MAX / 2 / sizeof(*responses))
            return NULL;
        size_t capacity = response_capacity != 0 ? response_capacity * 2 : 8;
        struct response *grown = urealloc(responses, capacity * sizeof(*grown));
        if (grown == NULL)
            return NULL;
        responses = grown;
        response_capacity = capacity;
    }
    struct response *slot = &responses[response_count++];
    *slot = (struct response){0};
    return slot;
}

static void finish_response(struct response *response, bool delivered) {
    if (response->registration != NULL) {
        if (delivered) {
            response->registration->ready = true;
            announce(response->registration->name,
                     response->registration->scope);
            if (response->registration->scope == AMBUS_PUBLIC_TAG)
                activate(AMBUS_NOTICE, response->registration->name,
                         response->registration->owner, AETHER_OK);
        } else {
            drop_registration(response->registration);
        }
    }
    if (response->message.capability != 0)
        (void)aether_destroy_handle(response->message.capability);
    (void)aether_destroy_handle(response->recipient);
    *response = (struct response){0};
}

static void dispatch(struct response *response,
                     const struct aether_completion *completion,
                     aether_handle_t received, int64_t now) {
    struct ambus_control control;
    bool client = completion->tag == AMBUS_CLIENT_TAG;
    bool driver = completion->tag == AMBUS_DRIVER_TAG;
    uint64_t scope = client || driver ? AMBUS_PUBLIC_TAG : completion->tag;
    if ((scope != AMBUS_PUBLIC_TAG && scope != AMBUS_MANAGEMENT_TAG) ||
        completion->flags != AETHER_COMPLETION_CHANNEL ||
        ambus_decode(completion, &control) != AETHER_OK ||
        control.status != 0 ||
        (control.name[0] == 0 && control.operation != AMBUS_ENUMERATE)) {
        if (received != 0)
            (void)aether_destroy_handle(received);
        return;
    }
    /* Routes are scoped before lookup, including watches and enumeration.
     * Only the public scope participates in device activation. */
    if (scope == AMBUS_PUBLIC_TAG &&
        name_begins(control.name, AMBUS_SESSION_PREFIX) &&
        (control.operation != AMBUS_ENUMERATE ||
         control.prefix_length >= sizeof(AMBUS_SESSION_PREFIX) - 1))
        scope = AMBUS_CLIENT_TAG;
    response->recipient = received;
    response->deadline = now + RESPONSE_TIMEOUT;
    response->message.cookie = completion->cookie;
    response->message.control_length = sizeof(control);
    struct registration *record = find_registration(control.name, scope);
    if (record != NULL &&
        aether_channel_status(record->channel) == AETHER_CLOSED) {
        if (record->ready)
            announce(record->name, scope);
        drop_registration(record);
        record = NULL;
    }
    control.status = AETHER_OK;
    bool registration = control.operation == AMBUS_REGISTER ||
                        control.operation == AMBUS_UNREGISTER;
    char assigned[AMBUS_NAME_SIZE];
    if (driver && registration)
        ambus_driver_name(assigned, completion->sender_program);
    if (registration &&
        ((client && scope != AMBUS_CLIENT_TAG) ||
         (driver && !names_equal(assigned, control.name)) ||
         !user_route_owner(control.name, completion->sender_identity.uid))) {
        control.status = AETHER_DENIED;
    } else if (control.operation == AMBUS_REGISTER) {
        if (record != NULL) {
            control.status = AETHER_EXISTS;
        } else {
            record = add_registration(control.name, scope);
            if (record == NULL) {
                control.status = AETHER_NO_MEMORY;
            } else {
                int64_t copy =
                    aether_duplicate_handle(received, 0, AMBUS_CHANNEL_RIGHTS);
                if (copy < 0) {
                    drop_registration(record);
                    control.status = (int32_t)copy;
                } else {
                    record->channel = (uint64_t)copy;
                    record->owner = completion->sender_program;
                    response->registration = record;
                }
            }
        }
    } else if (control.operation == AMBUS_UNREGISTER) {
        if (record == NULL) {
            control.status = AETHER_NOT_FOUND;
        } else if (record->owner != completion->sender_program) {
            control.status = AETHER_DENIED;
        } else {
            bool ready = record->ready;
            drop_registration(record);
            if (ready)
                announce(control.name, scope);
        }
    } else if (control.operation == AMBUS_LOOKUP ||
               control.operation == AMBUS_LOOKUP_OWNER ||
               control.operation == AMBUS_ENUMERATE) {
        if (control.operation == AMBUS_ENUMERATE) {
            record = next_registration(&control, scope);
            if (record != NULL)
                memcpy(control.name, record->name, sizeof(control.name));
        }
        if (record == NULL || !record->ready) {
            control.status = AETHER_NOT_FOUND;
            if (scope == AMBUS_PUBLIC_TAG &&
                control.operation != AMBUS_ENUMERATE)
                activate(AMBUS_DEMAND, control.name, 0, AETHER_OK);
        } else {
            int64_t copy = aether_duplicate_handle(record->channel, 0,
                                                   AMBUS_CHANNEL_RIGHTS);
            if (copy < 0) {
                control.status = (int32_t)copy;
            } else {
                response->message.capability = (uint64_t)copy;
                response->message.rights = AMBUS_CHANNEL_RIGHTS;
                if (control.operation == AMBUS_LOOKUP_OWNER) {
                    memset(control.name, 0, sizeof(control.name));
                    memcpy(control.name, &record->owner, sizeof(record->owner));
                }
            }
        }
    } else if (control.operation == AMBUS_WATCH) {
        int64_t copy =
            received != 0
                ? aether_duplicate_handle(received, 0, AMBUS_CHANNEL_RIGHTS)
                : AETHER_INVALID;
        struct watcher *slot =
            copy >= 0 ? watcher_slot(control.name, (aether_handle_t)copy, scope)
                      : NULL;
        if (copy < 0) {
            control.status = (int32_t)copy;
        } else if (slot == NULL) {
            (void)aether_destroy_handle((uint64_t)copy);
            control.status = AETHER_NO_MEMORY;
        } else {
            if (slot->channel != 0)
                (void)aether_destroy_handle(slot->channel);
            slot->channel = (uint64_t)copy;
            memcpy(slot->prefix, control.name, sizeof(slot->prefix));
        }
    } else {
        control.status = AETHER_NOT_SUPPORTED;
    }
    memcpy(response->message.control, &control, sizeof(control));
}

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size != sizeof(*bootstrap) || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    int64_t address = aether_queue_map(bootstrap->endpoint, 0, 0);
    if (address < 0)
        return (int)address;
    const struct aether_queue_header *mapping = (void *)(uintptr_t)address;
    int result = AETHER_OK;
    int64_t probe_deadline =
        aether_clock(AETHER_CLOCK_MONOTONIC) + RESPONSE_TIMEOUT;
    for (;;) {
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        for (size_t index = 0; index < response_count; ++index) {
            struct response *response = &responses[index];
            if (response->recipient == 0)
                continue;
            result =
                aether_channel_send(response->recipient, &response->message);
            if (result != AETHER_BUSY || now >= response->deadline)
                finish_response(response, result == AETHER_OK);
        }
        /* What the bus was sent, taken one request at a time into room for
         * it; a pipeline that is full is made larger, never refused. */
        for (;;) {
            struct response *response = free_response();
            if (response == NULL)
                break;
            struct aether_completion completion;
            aether_handle_t received;
            result = aether_queue_receive(bootstrap->endpoint, mapping,
                                          &completion, &received);
            if (result == AETHER_CLOSED)
                return AETHER_OK;
            if (result != AETHER_OK)
                break;
            dispatch(response, &completion, received, now);
        }
        if (now >= probe_deadline) {
            struct ambus_control probe = {.version = AMBUS_VERSION,
                                          .operation = AMBUS_PROBE};
            struct aether_message message = {.control_length = sizeof(probe)};
            memcpy(message.control, &probe, sizeof(probe));
            for (size_t index = 0; index < registry.capacity; ++index) {
                struct registration *entry =
                    (struct registration *)registry.entries[index].value;
                while (entry != NULL) {
                    struct registration *next = entry->same_hash;
                    if (entry->ready &&
                        aether_channel_send(entry->channel, &message) ==
                            AETHER_CLOSED) {
                        announce(entry->name, entry->scope);
                        drop_registration(entry);
                    }
                    entry = next;
                }
            }
            /* A watcher whose channel is closed is a program that stopped
             * waiting: its room is given back rather than held. */
            for (size_t index = 0; index < watcher_count;) {
                if (aether_channel_status(watchers[index].channel) ==
                    AETHER_CLOSED) {
                    (void)aether_destroy_handle(watchers[index].channel);
                    watchers[index] = watchers[--watcher_count];
                    continue;
                }
                ++index;
            }
            probe_deadline = now + RESPONSE_TIMEOUT;
        }
        flush_notices();
        bool pending = first_notice != NULL;
        for (size_t index = 0; index < response_count; ++index)
            pending = pending || responses[index].recipient != 0;
        if (pending)
            (void)aether_yield();
        else
            (void)aether_queue_wait(bootstrap->endpoint, mapping,
                                    (uint64_t)probe_deadline);
    }
}
