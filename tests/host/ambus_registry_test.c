#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define aether_main ambus_program_main
#include "../../ambus/main.c"
#undef aether_main

static unsigned int notices;
static aether_handle_t closed;
void *umalloc(size_t size) { return malloc(size); }
void *ucalloc(size_t count, size_t size) { return calloc(count, size); }
void *urealloc(void *data, size_t size) { return realloc(data, size); }
void ufree(void *data) { free(data); }
int64_t aether_duplicate_handle(aether_handle_t handle,
                                aether_handle_t destination, uint32_t rights) {
    (void)destination;
    (void)rights;
    return (int64_t)handle;
}
int aether_destroy_handle(aether_handle_t handle) {
    (void)handle;
    return 0;
}
int aether_channel_status(aether_handle_t handle) {
    return handle == closed ? AETHER_CLOSED : AETHER_OK;
}
int aether_channel_send(aether_handle_t handle,
                        const struct aether_message *message) {
    (void)handle;
    struct ambus_control control;
    memcpy(&control, message->control, sizeof(control));
    notices += control.operation == AMBUS_NOTICE;
    return AETHER_OK;
}
int64_t aether_clock(enum aether_clock kind) {
    (void)kind;
    return 0;
}
int aether_yield(void) { return 0; }
int64_t aether_queue_map(aether_handle_t queue, aether_handle_t space,
                         uint64_t hint) {
    (void)queue;
    (void)space;
    (void)hint;
    return AETHER_NOT_SUPPORTED;
}
int aether_queue_receive(aether_handle_t queue,
                         const struct aether_queue_header *mapping,
                         struct aether_completion *completion,
                         aether_handle_t *capability) {
    (void)queue;
    (void)mapping;
    (void)completion;
    (void)capability;
    return AETHER_CLOSED;
}
int aether_queue_wait(aether_handle_t queue,
                      const struct aether_queue_header *mapping,
                      uint64_t deadline) {
    (void)queue;
    (void)mapping;
    (void)deadline;
    return AETHER_CLOSED;
}

static struct ambus_control call_as(uint32_t operation, const char *name,
                                    uint64_t owner, uint32_t uid,
                                    uint64_t scope, uint32_t prefix,
                                    bool finish) {
    struct response *response = free_response();
    assert(response != NULL);
    struct ambus_control control = {.version = AMBUS_VERSION,
                                    .operation = operation,
                                    .prefix_length = prefix};
    memcpy(control.name, name, strlen(name));
    struct aether_completion completion = {.flags = AETHER_COMPLETION_CHANNEL,
                                           .control_length = sizeof(control),
                                           .sender_program = owner,
                                           .sender_identity.uid = uid,
                                           .tag = scope};
    memcpy(completion.control, &control, sizeof(control));
    dispatch(response, &completion, owner, 0);
    memcpy(&control, response->message.control, sizeof(control));
    if (finish)
        finish_response(response, true);
    return control;
}

static struct ambus_control call(uint32_t operation, const char *name,
                                 uint64_t owner, uint64_t scope,
                                 uint32_t prefix, bool finish) {
    return call_as(operation, name, owner, 0, scope, prefix, finish);
}

static void test_user_routes(void) {
    const char *name = AMBUS_USER_PREFIX "1000/example";
    assert(call_as(AMBUS_REGISTER, name, 1, 1001, AMBUS_CLIENT_TAG, 0, true)
               .status == AETHER_DENIED);
    assert(call_as(AMBUS_REGISTER, name, 1, 1000, AMBUS_CLIENT_TAG, 0, true)
               .status == AETHER_OK);
    assert(call_as(AMBUS_UNREGISTER, name, 1, 1001, AMBUS_CLIENT_TAG, 0, true)
               .status == AETHER_DENIED);
    assert(call_as(AMBUS_UNREGISTER, name, 1, 1000, AMBUS_CLIENT_TAG, 0, true)
               .status == AETHER_OK);
    assert(call_as(AMBUS_REGISTER, AMBUS_USER_PREFIX "01000/example", 1, 1000,
                   AMBUS_CLIENT_TAG, 0, true)
               .status == AETHER_DENIED);
}

int main(void) {
    test_user_routes();
    assert(call(AMBUS_WATCH, "disk/", 20, 0, 0, true).status == AETHER_OK);
    assert(call(AMBUS_REGISTER, "disk/z", 1, 0, 0, true).status == AETHER_OK);
    assert(call(AMBUS_REGISTER, "disk/a", 1, 0, 0, true).status == AETHER_OK);
    assert(notices == 2);
    assert(call(AMBUS_REGISTER, "disk/m", 2, AMBUS_MANAGEMENT_TAG, 0, true)
               .status == AETHER_OK);
    assert(notices == 2);
    assert(call(AMBUS_LOOKUP, "disk/m", 1, AMBUS_CLIENT_TAG, 0, true).status ==
           AETHER_NOT_FOUND);
    assert(call(AMBUS_LOOKUP, "disk/a", 3, AMBUS_CLIENT_TAG, 0, true).status ==
           AETHER_OK);
    assert(
        call(AMBUS_REGISTER, "disk/x", 1, AMBUS_CLIENT_TAG, 0, true).status ==
        AETHER_DENIED);
    assert(
        call(AMBUS_UNREGISTER, "disk/a", 1, AMBUS_CLIENT_TAG, 0, true).status ==
        AETHER_DENIED);
    struct ambus_control result =
        call(AMBUS_ENUMERATE, "disk/", 3, AMBUS_CLIENT_TAG, 5, true);
    assert(result.status == AETHER_OK && strcmp(result.name, "disk/a") == 0);
    result = call(AMBUS_ENUMERATE, "disk/a", 3, 0, 5, true);
    assert(result.status == AETHER_OK && strcmp(result.name, "disk/z") == 0);
    assert(call(AMBUS_ENUMERATE, "disk/z", 3, 0, 5, true).status ==
           AETHER_NOT_FOUND);
    assert(call(AMBUS_UNREGISTER, "disk/a", 2, 0, 0, true).status ==
           AETHER_DENIED);
    assert(call(AMBUS_REGISTER, "disk/a", 2, 0, 0, true).status ==
           AETHER_EXISTS);
    unsigned int before = notices;
    assert(call(AMBUS_UNREGISTER, "disk/a", 1, 0, 0, true).status == AETHER_OK);
    assert(notices == before + 1);
    assert(call(AMBUS_LOOKUP, "disk/a", 3, 0, 0, true).status ==
           AETHER_NOT_FOUND);
    assert(call(AMBUS_REGISTER, "disk/a", 2, 0, 0, true).status == AETHER_OK);
    closed = 2;
    assert(call(AMBUS_REGISTER, "disk/a", 3, 0, 0, true).status == AETHER_OK);
    closed = 0;
    assert(call(AMBUS_REGISTER, "disk/pending", 4, 0, 0, false).status ==
           AETHER_OK);
    assert(call(AMBUS_UNREGISTER, "disk/pending", 4, 0, 0, true).status ==
           AETHER_OK);
    for (size_t i = 0; i < response_count; ++i)
        if (responses[i].recipient != 0)
            finish_response(&responses[i], true);
    assert(call(AMBUS_LOOKUP, "disk/pending", 3, 0, 0, true).status ==
           AETHER_NOT_FOUND);
    while (registry.count != 0)
        for (size_t i = 0; i < registry.capacity; ++i)
            if (registry.entries[i].value != NULL) {
                drop_registration(registry.entries[i].value);
                break;
            }
    uhashmap_destroy(&registry);
    free(watchers);
    free(responses);
    puts("ambus registry: prefix enumeration, scopes, owner checks, withdrawal "
         "notices and pending ACK removal passed");
    return 0;
}
