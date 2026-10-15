#include "control.h"
#include "signal.h"
#include <aether/string.h>
#include <aether/syscall.h>

static aether_handle_t queue;
static uintptr_t queue_mapping;
static _Atomic uint64_t next_tag = 1;

int posix_control_init(void) {
    int64_t created = aether_queue_create(128);
    if (created < 0)
        return (int)created;
    queue = (uint64_t)created;
    int64_t mapping = aether_queue_map(queue, 0, 0);
    if (mapping < 0) {
        (void)aether_destroy_handle(queue);
        queue = 0;
        return (int)mapping;
    }
    queue_mapping = (uintptr_t)mapping;
    return AETHER_OK;
}

void posix_control_close(struct posix_process *process) {
    if (process->control_channel != 0) {
        (void)aether_channel_close(process->control_channel);
        (void)aether_destroy_handle(process->control_channel);
    }
    process->control_channel = 0;
    process->control_tag = 0;
    process->cancel_cookie = 0;
    process->wait_cancelled = false;
}

int64_t posix_control_channel(uint64_t *tag) {
    if (next_tag == UINT64_MAX)
        return AETHER_LIMIT;
    *tag = next_tag++;
    return aether_channel_create_tagged(queue, *tag);
}

int posix_control_open(struct posix_process *process) {
    uint64_t tag;
    int64_t channel = posix_control_channel(&tag);
    if (channel < 0)
        return (int)channel;
    posix_control_close(process);
    process->control_channel = (uint64_t)channel;
    process->control_tag = tag;
    return AETHER_OK;
}

void posix_control_observe(struct aether_queue_wait *wait) {
    const struct aether_queue_header *header = (void *)queue_mapping;
    *wait = (struct aether_queue_wait){
        queue, atomic_load_explicit(&header->tail, memory_order_acquire)};
}

bool posix_control_poll(uint64_t now) {
    bool work = posix_signal_poll(now);
    for (size_t count = 0; count < 32; ++count) {
        struct aether_completion completion;
        aether_handle_t capability;
        int result = aether_queue_receive(queue, (void *)queue_mapping,
                                          &completion, &capability);
        if (result != AETHER_OK)
            break;
        work = true;
        if (completion.control_length != sizeof(struct aether_posix_control) ||
            completion.offset != 0 || completion.length != 0) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        struct aether_posix_control control;
        memcpy(&control, completion.control, sizeof(control));
        if (control.version != AETHER_POSIX_VERSION || control.status != 0 ||
            control.flags != 0) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        bool routed = false;
        for (size_t index = 0; index < posix_process_capacity; ++index) {
            struct posix_process *process = posix_processes[index];
            if (process != NULL && process->pid != 0 &&
                process->state == AETHER_POSIX_RUNNING &&
                process->control_tag != 0 &&
                process->control_tag == completion.tag) {
                routed = true;
                if (completion.sender_thread == 0 ||
                    !posix_sender_matches(process, completion.sender_program))
                    break;
                if (control.operation == AETHER_SIGNAL_CONNECT &&
                    completion.flags == AETHER_COMPLETION_CHANNEL &&
                    capability != 0) {
                    posix_signal_connect(process, &control, &completion,
                                         capability);
                    capability = 0;
                } else if (control.operation == AETHER_POSIX_CANCEL_WAIT &&
                           completion.flags == 0 && capability == 0) {
                    bool valid = true;
                    for (size_t argument = 0; argument < 6; ++argument)
                        valid = valid && control.arguments[argument] == 0;
                    if (valid)
                        posix_cancel_wait(process, completion.cookie);
                }
                break;
            }
        }
        if (!routed && capability == 0 && completion.flags == 0)
            posix_signal_request(&control, &completion);
        if (capability != 0)
            (void)aether_destroy_handle(capability);
    }
    return work;
}
