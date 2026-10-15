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
    uint64_t current = atomic_load_explicit(&next_tag, memory_order_relaxed);
    do {
        if (current == UINT64_MAX)
            return AETHER_LIMIT;
    } while (!atomic_compare_exchange_weak_explicit(
        &next_tag, &current, current + 1, memory_order_relaxed,
        memory_order_relaxed));
    *tag = current;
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

/* The control queue is drained by the dispatcher. Jobs retain a process
 * reference until its worker finishes; a busy process never stalls the other
 * control clients or the driver completion service. */
#define CONTROL_JOBS 128U

enum control_state {
    CONTROL_FREE,
    CONTROL_QUEUED,
    CONTROL_RUNNING,
    CONTROL_DONE
};
struct control_job {
    _Atomic uint32_t state;
    struct posix_process *process;
    struct aether_completion completion;
    aether_handle_t capability;
    bool connecting;
};
static struct control_job jobs[CONTROL_JOBS];

static void release_job(struct control_job *job) {
    if (job->capability != 0)
        (void)aether_destroy_handle(job->capability);
    session_pool_put(&posix_process_pool, job->process);
    job->process = NULL;
    job->capability = 0;
    atomic_store_explicit(&job->state, CONTROL_FREE, memory_order_release);
}

void posix_control_run(uintptr_t argument) {
    struct control_job *job = (void *)argument;
    struct aether_posix_control control;
    memcpy(&control, job->completion.control, sizeof(control));
    struct posix_process *process = job->process;
    if (job->completion.sender_thread != 0 &&
        posix_sender_matches(process, job->completion.sender_program)) {
        if (job->connecting && control.operation == AETHER_SIGNAL_CONNECT &&
            job->completion.flags == AETHER_COMPLETION_CHANNEL &&
            job->capability != 0) {
            posix_signal_connect(process, &control, &job->completion,
                                 job->capability);
            job->capability = 0;
        } else if (job->connecting &&
                   control.operation == AETHER_POSIX_CANCEL_WAIT &&
                   job->completion.flags == 0 && job->capability == 0) {
            bool valid = true;
            for (size_t index = 0; index < 6; ++index)
                valid = valid && control.arguments[index] == 0;
            if (valid)
                posix_cancel_wait(process, job->completion.cookie);
        } else if (!job->connecting && job->capability == 0 &&
                   job->completion.flags == 0) {
            posix_signal_request(&control, &job->completion);
        }
        (void)posix_signal_poll(process,
                                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC));
    }
    posix_finish(process);
    atomic_store_explicit(&job->state, CONTROL_DONE, memory_order_release);
}

bool posix_control_poll(bool (*post)(struct posix_process *, uintptr_t)) {
    bool work = false;
    for (size_t index = 0; index < CONTROL_JOBS; ++index) {
        struct control_job *job = &jobs[index];
        uint32_t state =
            atomic_load_explicit(&job->state, memory_order_acquire);
        if (state == CONTROL_DONE) {
            release_job(job);
            work = true;
        } else if (state == CONTROL_QUEUED) {
            if (!job->process->dispatchable ||
                job->process->state != AETHER_POSIX_RUNNING ||
                job->process->reap_pending || job->process->exit_pending) {
                release_job(job);
                work = true;
            } else {
                /* Publish before posting: a worker may already finish inside
                 * post. */
                atomic_store_explicit(&job->state, CONTROL_RUNNING,
                                      memory_order_release);
                if (!post(job->process, (uintptr_t)job))
                    atomic_store_explicit(&job->state, CONTROL_QUEUED,
                                          memory_order_release);
                else
                    work = true;
            }
        }
    }
    for (size_t count = 0; count < 32; ++count) {
        struct control_job *job = NULL;
        for (size_t index = 0; index < CONTROL_JOBS; ++index)
            if (atomic_load_explicit(&jobs[index].state,
                                     memory_order_relaxed) == CONTROL_FREE) {
                job = &jobs[index];
                break;
            }
        if (job == NULL)
            break;
        struct aether_completion completion;
        aether_handle_t capability;
        if (aether_queue_receive(queue, (void *)queue_mapping, &completion,
                                 &capability) != AETHER_OK)
            break;
        work = true;
        struct aether_posix_control control;
        memcpy(&control, completion.control, sizeof(control));
        if (completion.control_length != sizeof(control) ||
            completion.offset != 0 || completion.length != 0 ||
            control.version != AETHER_POSIX_VERSION || control.status != 0 ||
            control.flags != 0) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        struct posix_process *process = NULL;
        ulock_lock(&posix_process_pool.lock);
        for (size_t index = 0; index < posix_process_capacity; ++index) {
            struct posix_process *candidate = posix_processes[index];
            if (candidate != NULL && candidate->pid != 0 &&
                candidate->control_tag != 0 &&
                candidate->control_tag == completion.tag &&
                !candidate->tearing_down) {
                process =
                    session_pool_hold_locked(&posix_process_pool, candidate);
                break;
            }
        }
        ulock_unlock(&posix_process_pool.lock);
        bool connecting = process != NULL;
        if (process == NULL)
            process = posix_signal_owner(completion.tag);
        if (process == NULL) {
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            continue;
        }
        job->process = process;
        job->completion = completion;
        job->capability = capability;
        job->connecting = connecting;
        atomic_store_explicit(&job->state, CONTROL_QUEUED,
                              memory_order_release);
    }
    return work;
}
