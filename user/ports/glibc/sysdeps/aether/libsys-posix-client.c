#include <aether/posix.h>
#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <stdbool.h>

_Static_assert(sizeof(struct aether_posix_control) == AETHER_IPC_CONTROL_SIZE,
               "POSIX control ABI");

static void build_request(struct aether_message *message,
                          const struct aether_posix_control *control,
                          aether_handle_t capability, uint64_t length,
                          uint32_t rights, uint64_t cookie) {
    *message = (struct aether_message){.capability = capability,
                                       .length = length,
                                       .rights = rights,
                                       .cookie = cookie,
                                       .control_length = sizeof(*control)};
    memcpy(message->control, control, sizeof(*control));
}

int aether_posix_submit(struct aether_posix_client *client,
                        const struct aether_posix_control *control,
                        aether_handle_t capability, uint64_t length,
                        uint32_t rights, uint64_t cookie) {
    struct aether_message message;
    build_request(&message, control, capability, length, rights, cookie);
    return aether_channel_send(client->session, &message);
}

int aether_posix_call(struct aether_posix_client *client,
                      const struct aether_posix_control *control,
                      aether_handle_t capability, uint64_t length,
                      uint32_t rights, uint64_t cookie, uint64_t deadline) {
    struct aether_message message;
    build_request(&message, control, capability, length, rights, cookie);
    return aether_channel_call(
        client->session, &message, client->queue,
        (const struct aether_queue_header *)client->queue_address, deadline);
}

int aether_posix_receive(struct aether_posix_client *client,
                         struct aether_posix_control *control,
                         aether_handle_t *capability, uint64_t *cookie) {
    return aether_posix_receive_message(client, control, capability, cookie,
                                        NULL);
}

int aether_posix_receive_message(struct aether_posix_client *client,
                                 struct aether_posix_control *control,
                                 aether_handle_t *capability, uint64_t *cookie,
                                 struct aether_completion *details) {
    for (;;) {
        struct aether_completion completion;
        int result =
            aether_queue_receive(client->queue, (void *)client->queue_address,
                                 &completion, capability);
        if (result != AETHER_OK)
            return result;
        if (completion.control_length != sizeof(*control)) {
            if (*capability != 0)
                (void)aether_destroy_handle(*capability);
            *capability = 0;
            return AETHER_INVALID;
        }
        memcpy(control, completion.control, sizeof(*control));
        if (control->version != AETHER_POSIX_VERSION) {
            if (*capability != 0)
                (void)aether_destroy_handle(*capability);
            *capability = 0;
            return AETHER_NOT_SUPPORTED;
        }
        if (control->operation == AETHER_POSIX_PROBE &&
            completion.cookie == 0 && *capability == 0)
            continue;
        *cookie = completion.cookie;
        if (details != NULL)
            *details = completion;
        return AETHER_OK;
    }
}

static int await(struct aether_posix_client *client, uint32_t operation,
                 uint64_t expected, struct aether_posix_control *control,
                 aether_handle_t *capability) {
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(5000000000);
    for (;;) {
        uint64_t cookie;
        int result = aether_posix_receive(client, control, capability, &cookie);
        if (result == AETHER_OK) {
            if (cookie == expected && control->operation == operation)
                return control->status;
            if (*capability != 0)
                (void)aether_destroy_handle(*capability);
            *capability = 0;
            return AETHER_INVALID;
        }
        if (result != AETHER_BUSY ||
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return result;
        result = aether_queue_wait(client->queue, (void *)client->queue_address,
                                   deadline);
        if (result != AETHER_OK && result != AETHER_INTERRUPTED)
            return result;
    }
}

void aether_posix_close(struct aether_posix_client *client) {
    if (client->session != 0) {
        struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                               .operation = AETHER_POSIX_EXIT};
        (void)aether_posix_submit(client, &control, 0, 0, 0,
                                  ++client->next_cookie);
    }
    aether_posix_dispose(client);
}

void aether_posix_dispose(struct aether_posix_client *client) {
    if (client->control != 0)
        (void)aether_destroy_handle(client->control);
    if (client->session != 0)
        (void)aether_destroy_handle(client->session);
    if (client->view_size != 0)
        (void)aether_unmap(0, client->view_address, client->view_size);
    if (client->memory != 0)
        (void)aether_destroy_handle(client->memory);
    if (client->queue_address != 0) {
        const struct aether_queue_header *header =
            (void *)client->queue_address;
        (void)aether_unmap(0, client->queue_address, header->mapping_size);
    }
    if (client->reply != 0)
        (void)aether_destroy_handle(client->reply);
    if (client->queue != 0)
        (void)aether_destroy_handle(client->queue);
    *client = (struct aether_posix_client){0};
}

int aether_posix_open(struct aether_posix_client *client,
                      const struct aether_bootstrap *bootstrap) {
    if (client == NULL || bootstrap == NULL ||
        bootstrap->version != AETHER_BOOT_VERSION ||
        bootstrap->size != sizeof(*bootstrap) ||
        (bootstrap->posix == 0 && bootstrap->endpoint == 0))
        return AETHER_INVALID;
    *client = (struct aether_posix_client){0};
    bool inherited = bootstrap->posix != 0;
    int64_t endpoint =
        inherited
            ? aether_duplicate_handle(bootstrap->posix, 0, AMBUS_CHANNEL_RIGHTS)
            : ambus_resolve(bootstrap->endpoint, "system/posix",
                            UINT64_C(5000000000));
    if (endpoint < 0)
        return (int)endpoint;
    int64_t handle = aether_queue_create(32);
    int result = handle < 0 ? (int)handle : AETHER_OK;
    if (result != AETHER_OK)
        goto fail_endpoint;
    client->queue = (uint64_t)handle;
    int64_t queue_mapping = aether_queue_map(client->queue, 0, 0);
    result = queue_mapping < 0 ? (int)queue_mapping : AETHER_OK;
    if (result != AETHER_OK)
        goto fail_endpoint;
    client->queue_address = (uintptr_t)queue_mapping;
    handle = aether_channel_create(client->queue);
    if (handle < 0) {
        result = (int)handle;
        goto fail_endpoint;
    }
    client->reply = (uint64_t)handle;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = inherited ? AETHER_POSIX_BIND : AETHER_POSIX_CONNECT};
    struct aether_message message = {.capability = client->reply,
                                     .rights = AETHER_RIGHT_WRITE,
                                     .control_length = sizeof(control),
                                     .cookie = ++client->next_cookie};
    memcpy(message.control, &control, sizeof(control));
    result = aether_channel_send((uint64_t)endpoint, &message);
    if (result != AETHER_OK)
        goto fail_endpoint;
    aether_handle_t received = 0;
    result = await(client, control.operation, client->next_cookie, &control,
                   &received);
    if (result != AETHER_OK || received == 0) {
        if (received != 0)
            (void)aether_destroy_handle(received);
        result = result == AETHER_OK ? AETHER_INVALID : result;
        goto fail_endpoint;
    }
    client->session = received;
    (void)aether_destroy_handle((uint64_t)endpoint);
    endpoint = 0;
    control = (struct aether_posix_control){.version = AETHER_POSIX_VERSION,
                                            .operation = AETHER_POSIX_VIEW};
    result =
        aether_posix_submit(client, &control, 0, 0, 0, ++client->next_cookie);
    if (result != AETHER_OK)
        goto fail_endpoint;
    received = 0;
    result = await(client, AETHER_POSIX_VIEW, client->next_cookie, &control,
                   &received);
    client->memory = received;
    if (result != AETHER_OK || received == 0 ||
        control.arguments[0] < sizeof(struct aether_posix_view) ||
        control.arguments[0] > AETHER_INFO_MAX_READ) {
        result = result == AETHER_OK ? AETHER_INVALID : result;
        goto fail_endpoint;
    }
    int64_t mapped = aether_map_any(0, received, 0, control.arguments[0],
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    result = mapped < 0 ? (int)mapped : AETHER_OK;
    if (result != AETHER_OK)
        goto fail_endpoint;
    client->view_address = (uintptr_t)mapped;
    client->view_size = control.arguments[0];
    const struct aether_posix_view *view = (void *)(uintptr_t)mapped;
    if (view->version != AETHER_POSIX_VERSION ||
        view->fd_limit != AETHER_POSIX_FD_LIMIT) {
        result = AETHER_INVALID;
        goto fail_endpoint;
    }
    control = (struct aether_posix_control){.version = AETHER_POSIX_VERSION,
                                            .operation = AETHER_POSIX_CONTROL};
    result =
        aether_posix_submit(client, &control, 0, 0, 0, ++client->next_cookie);
    if (result != AETHER_OK)
        goto fail_endpoint;
    received = 0;
    result = await(client, AETHER_POSIX_CONTROL, client->next_cookie, &control,
                   &received);
    client->control = received;
    if (result != AETHER_OK || received == 0) {
        result = result == AETHER_OK ? AETHER_INVALID : result;
        goto fail_endpoint;
    }
    /* Hand the server a handle to this program's main thread, so that it can
     * park, clone, interrupt and stop it -- which is what forking, exec'ing
     * and being signalled are made of, and which it cannot come by itself
     * because it did not create this program; see the note on
     * `AETHER_POSIX_THREAD`. A program the server started said so by binding
     * and does not send this: `inherited` is true exactly when the server is
     * already the one that made this process, which is also exactly when it
     * already holds the thread.
     *
     * The answer is waited for here rather than left to the server to get to
     * when it gets to it. Everything after this point on this connection may
     * be a request that needs the thread -- a fork is the first thing a shell
     * does -- and a hand-over the server had not read yet would see that fork
     * refused for want of one. */
    if (!inherited && bootstrap->self != 0) {
        struct aether_posix_control thread = {.version = AETHER_POSIX_VERSION,
                                              .operation = AETHER_POSIX_THREAD};
        struct aether_message handover = {.capability = bootstrap->self,
                                          .rights = AETHER_POSIX_THREAD_RIGHTS,
                                          .control_length = sizeof(thread),
                                          .cookie = ++client->next_cookie};
        memcpy(handover.control, &thread, sizeof(thread));
        result = aether_channel_send(client->session, &handover);
        if (result != AETHER_OK)
            goto fail_endpoint;
        received = 0;
        result = await(client, AETHER_POSIX_THREAD, client->next_cookie,
                       &thread, &received);
        if (result != AETHER_OK || received != 0) {
            if (received != 0)
                (void)aether_destroy_handle(received);
            result = result == AETHER_OK ? AETHER_INVALID : result;
            goto fail_endpoint;
        }
    }
    return AETHER_OK;
fail_endpoint:
    if (endpoint > 0)
        (void)aether_destroy_handle((uint64_t)endpoint);
    aether_posix_close(client);
    return result;
}

int aether_posix_cancel_wait(struct aether_posix_client *client,
                             uint64_t cookie) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION, .operation = AETHER_POSIX_CANCEL_WAIT};
    struct aether_message message = {.cookie = cookie,
                                     .control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    return aether_channel_send(client->control, &message);
}

int aether_posix_snapshot(const struct aether_posix_view *view,
                          uint32_t descriptor,
                          struct aether_posix_snapshot *snapshot) {
    if (view->version != AETHER_POSIX_VERSION ||
        descriptor >= AETHER_POSIX_FD_LIMIT)
        return AETHER_INVALID;
    for (unsigned int attempt = 0; attempt < 64; ++attempt) {
        uint64_t sequence =
            atomic_load_explicit(&view->sequence, memory_order_acquire);
        if ((sequence & 1U) != 0)
            continue;
        const struct aether_posix_fd_view *fd = &view->descriptors[descriptor];
        *snapshot = (struct aether_posix_snapshot){
            .pid = atomic_load_explicit(&view->pid, memory_order_relaxed),
            .ppid = atomic_load_explicit(&view->ppid, memory_order_relaxed),
            .pgid = atomic_load_explicit(&view->pgid, memory_order_relaxed),
            .sid = atomic_load_explicit(&view->sid, memory_order_relaxed),
            .state = atomic_load_explicit(&view->state, memory_order_relaxed),
            .umask = atomic_load_explicit(&view->umask, memory_order_relaxed),
            .uid = atomic_load_explicit(&view->uid, memory_order_relaxed),
            .gid = atomic_load_explicit(&view->gid, memory_order_relaxed),
            .euid = atomic_load_explicit(&view->euid, memory_order_relaxed),
            .egid = atomic_load_explicit(&view->egid, memory_order_relaxed),
            .suid = atomic_load_explicit(&view->suid, memory_order_relaxed),
            .sgid = atomic_load_explicit(&view->sgid, memory_order_relaxed),
            .group_count =
                atomic_load_explicit(&view->group_count, memory_order_relaxed),
            .object = atomic_load_explicit(&fd->object, memory_order_relaxed),
            .offset = atomic_load_explicit(&fd->offset, memory_order_relaxed),
            .inode = atomic_load_explicit(&fd->inode, memory_order_relaxed),
            .descriptor_flags = atomic_load_explicit(&fd->descriptor_flags,
                                                     memory_order_relaxed),
            .status_flags =
                atomic_load_explicit(&fd->status_flags, memory_order_relaxed)};
        atomic_thread_fence(memory_order_acquire);
        if (sequence ==
            atomic_load_explicit(&view->sequence, memory_order_acquire))
            return AETHER_OK;
    }
    return AETHER_BUSY;
}
