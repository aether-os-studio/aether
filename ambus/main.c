#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/syscall.h>
#include <stdbool.h>

#define REGISTRY_CAPACITY 128
#define RESPONSE_CAPACITY 64
#define RESPONSE_TIMEOUT INT64_C(1000000000)

extern void *memcpy(void *destination, const void *source, size_t length);

struct registration {
    char name[AMBUS_NAME_SIZE];
    aether_handle_t channel;
    bool ready;
    uint64_t scope;
};

struct response {
    aether_handle_t recipient;
    struct aether_message message;
    int64_t deadline;
    struct registration *registration;
};

static struct registration registry[REGISTRY_CAPACITY];
static struct response responses[RESPONSE_CAPACITY];

static int names_equal(const char *first, const char *second) {
    while (*first != 0 && *first == *second) {
        ++first;
        ++second;
    }
    return *first == *second;
}

static struct registration *find_registration(const char *name,
                                              uint64_t scope) {
    for (size_t index = 0; index < REGISTRY_CAPACITY; ++index) {
        if (registry[index].channel != 0 && registry[index].scope == scope &&
            names_equal(name, registry[index].name))
            return &registry[index];
    }
    return NULL;
}

static void finish_response(struct response *response, bool delivered) {
    if (response->registration != NULL) {
        if (delivered) {
            response->registration->ready = true;
        } else {
            (void)aether_destroy_handle(response->registration->channel);
            *response->registration = (struct registration){0};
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
    if ((completion->tag != AMBUS_PUBLIC_TAG &&
         completion->tag != AMBUS_MANAGEMENT_TAG) ||
        completion->flags != AETHER_COMPLETION_CHANNEL ||
        ambus_decode(completion, &control) != AETHER_OK ||
        control.status != 0 || control.name[0] == 0) {
        if (received != 0)
            (void)aether_destroy_handle(received);
        return;
    }
    response->recipient = received;
    response->deadline = now + RESPONSE_TIMEOUT;
    response->message.cookie = completion->cookie;
    response->message.control_length = sizeof(control);
    struct registration *record =
        find_registration(control.name, completion->tag);
    control.status = AETHER_OK;
    if (control.operation == AMBUS_REGISTER) {
        if (record != NULL) {
            control.status = AETHER_EXISTS;
        } else {
            for (size_t index = 0; index < REGISTRY_CAPACITY; ++index) {
                if (registry[index].channel == 0) {
                    record = &registry[index];
                    break;
                }
            }
            if (record == NULL) {
                control.status = AETHER_LIMIT;
            } else {
                int64_t copy =
                    aether_duplicate_handle(received, 0, AMBUS_CHANNEL_RIGHTS);
                if (copy < 0) {
                    control.status = (int32_t)copy;
                } else {
                    record->channel = (uint64_t)copy;
                    record->scope = completion->tag;
                    memcpy(record->name, control.name, sizeof(record->name));
                    response->registration = record;
                }
            }
        }
    } else if (control.operation == AMBUS_LOOKUP) {
        if (record == NULL || !record->ready) {
            control.status = AETHER_NOT_FOUND;
        } else {
            int64_t copy = aether_duplicate_handle(record->channel, 0,
                                                   AMBUS_CHANNEL_RIGHTS);
            if (copy < 0) {
                control.status = (int32_t)copy;
            } else {
                response->message.capability = (uint64_t)copy;
                response->message.rights = AMBUS_CHANNEL_RIGHTS;
            }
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
        for (size_t index = 0; index < RESPONSE_CAPACITY; ++index) {
            struct response *response = &responses[index];
            if (response->recipient != 0) {
                result = aether_channel_send(response->recipient,
                                             &response->message);
                if (result != AETHER_BUSY || now >= response->deadline)
                    finish_response(response, result == AETHER_OK);
            }
            if (response->recipient == 0) {
                struct aether_completion completion;
                aether_handle_t received;
                result = aether_queue_receive(bootstrap->endpoint, mapping,
                                              &completion, &received);
                if (result == AETHER_CLOSED)
                    return AETHER_OK;
                if (result == AETHER_OK)
                    dispatch(response, &completion, received, now);
            }
        }
        if (now >= probe_deadline) {
            struct ambus_control probe = {.version = AMBUS_VERSION,
                                          .operation = AMBUS_PROBE};
            struct aether_message message = {.control_length = sizeof(probe)};
            memcpy(message.control, &probe, sizeof(probe));
            for (size_t index = 0; index < REGISTRY_CAPACITY; ++index) {
                if (registry[index].channel != 0 && registry[index].ready &&
                    aether_channel_send(registry[index].channel, &message) ==
                        AETHER_CLOSED) {
                    (void)aether_destroy_handle(registry[index].channel);
                    registry[index] = (struct registration){0};
                }
            }
            probe_deadline = now + RESPONSE_TIMEOUT;
        }
        bool pending = false;
        for (size_t index = 0; index < RESPONSE_CAPACITY; ++index)
            pending = pending || responses[index].recipient != 0;
        if (pending)
            (void)aether_yield();
        else
            (void)aether_queue_wait(bootstrap->endpoint, mapping,
                                    (uint64_t)probe_deadline);
    }
}
