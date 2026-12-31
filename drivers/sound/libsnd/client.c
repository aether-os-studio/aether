#include <snd.h>
#include <aether/string.h>
#include <aether/syscall.h>

#define SND_TIMEOUT UINT64_C(5000000000)

static int receive(struct snd_client *client, struct snd_control *control,
                   struct aether_completion *completion,
                   aether_handle_t *capability, uint64_t deadline) {
    for (;;) {
        int result = aether_queue_receive(client->queue, client->mapping,
                                          completion, capability);
        if (result == AETHER_OK)
            return snd_decode(completion, control);
        if (result != AETHER_BUSY || !deadline)
            return result;
        if (client->session &&
            aether_channel_status(client->session) != AETHER_OK)
            return AETHER_CLOSED;
        result = aether_queue_wait(client->queue, client->mapping, deadline);
        if (result != AETHER_OK)
            return result;
    }
}

int snd_client_open(struct snd_client *client, aether_handle_t endpoint) {
    *client = (struct snd_client){0};
    int64_t handle = aether_queue_create(AETHER_QUEUE_MAX_CAPACITY);
    if (handle < 0)
        return (int)handle;
    client->queue = (aether_handle_t)handle;
    int64_t address = aether_queue_map(client->queue, 0, 0);
    if (address < 0) {
        snd_client_close(client);
        return (int)address;
    }
    client->mapping = (const void *)(uintptr_t)address;
    handle = aether_channel_create(client->queue);
    if (handle < 0) {
        snd_client_close(client);
        return (int)handle;
    }
    struct snd_control control = {.version = SND_VERSION,
                                  .operation = SND_CONNECT};
    struct aether_message message = {.capability = (aether_handle_t)handle,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .cookie = ++client->next_cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    int result = aether_channel_send(endpoint, &message);
    (void)aether_destroy_handle((aether_handle_t)handle);
    struct aether_completion completion;
    aether_handle_t session = 0;
    if (result == AETHER_OK)
        result = receive(client, &control, &completion, &session,
                         (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                             SND_TIMEOUT);
    if (result == AETHER_OK &&
        (control.operation != SND_CONNECT ||
         completion.cookie != client->next_cookie ||
         completion.flags != AETHER_COMPLETION_CHANNEL || !session))
        result = AETHER_INVALID;
    if (result == AETHER_OK)
        result = control.status;
    if (result != AETHER_OK) {
        if (session)
            (void)aether_destroy_handle(session);
        snd_client_close(client);
        return result;
    }
    client->session = session;
    return AETHER_OK;
}

void snd_client_close(struct snd_client *client) {
    if (client->session)
        (void)aether_destroy_handle(client->session);
    if (client->mapping)
        (void)aether_unmap(0, (uintptr_t)client->mapping,
                           client->mapping->mapping_size);
    if (client->queue)
        (void)aether_destroy_handle(client->queue);
    *client = (struct snd_client){0};
}

int snd_client_send(struct snd_client *client, uint32_t operation,
                    const uint64_t *arguments, aether_handle_t memory,
                    uint32_t rights, uint64_t offset, uint64_t length,
                    uint64_t *cookie) {
    if (!client->session || operation == SND_CONNECT)
        return AETHER_INVALID;
    struct snd_control control = {.version = SND_VERSION,
                                  .operation = operation};
    if (arguments)
        memcpy(control.arguments, arguments, sizeof(control.arguments));
    uint64_t next = ++client->next_cookie;
    int result = snd_send(client->session, &control, memory, rights, offset,
                          length, next);
    if (result == AETHER_OK && cookie)
        *cookie = next;
    return result;
}

int snd_client_receive_object(struct snd_client *client,
                              struct snd_control *control, uint64_t *cookie,
                              aether_handle_t *object, uint64_t *length,
                              uint64_t deadline) {
    if (object)
        *object = 0;
    if (length)
        *length = 0;
    struct aether_completion completion;
    aether_handle_t capability = 0;
    int result = receive(client, control, &completion, &capability, deadline);
    if (result == AETHER_OK && object != NULL) {
        *object = capability;
        if (length)
            *length = completion.length;
    } else if (capability) {
        (void)aether_destroy_handle(capability);
        if (result == AETHER_OK)
            result = AETHER_INVALID;
    }
    if (result == AETHER_OK && cookie)
        *cookie = completion.cookie;
    return result;
}

int snd_client_receive(struct snd_client *client, struct snd_control *control,
                       uint64_t *cookie, uint64_t deadline) {
    return snd_client_receive_object(client, control, cookie, NULL, NULL,
                                     deadline);
}

int snd_client_call(struct snd_client *client, uint32_t operation,
                    const uint64_t *arguments, struct snd_control *reply) {
    uint64_t cookie;
    int result =
        snd_client_send(client, operation, arguments, 0, 0, 0, 0, &cookie);
    if (result != AETHER_OK)
        return result;
    uint64_t received;
    result = snd_client_receive(client, reply, &received,
                                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                                    SND_TIMEOUT);
    if (result == AETHER_OK &&
        (received != cookie || reply->operation != operation))
        result = AETHER_INVALID;
    return result == AETHER_OK ? reply->status : result;
}

int snd_client_pcm_info(struct snd_client *client, uint32_t stream,
                        struct aether_snd_pcm_info *info) {
    uint64_t arguments[SND_SLOTS] = {stream};
    uint64_t cookie;
    int status =
        snd_client_send(client, SND_PCM_INFO, arguments, 0, 0, 0, 0, &cookie);
    if (status)
        return status;
    struct snd_control reply;
    aether_handle_t memory;
    uint64_t received, length;
    status = snd_client_receive_object(
        client, &reply, &received, &memory, &length,
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + SND_TIMEOUT);
    if (!status && (received != cookie || reply.operation != SND_PCM_INFO))
        status = AETHER_INVALID;
    if (!status)
        status = reply.status;
    if (!status)
        status = !memory || length < sizeof(*info)
                     ? AETHER_INVALID
                     : aether_memory_read(memory, 0, info, sizeof(*info));
    if (memory)
        (void)aether_destroy_handle(memory);
    return status;
}
