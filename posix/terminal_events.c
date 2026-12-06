#include "terminal.h"
#include "credential.h"
#include "group.h"
#include "signal.h"
#include "vt.h"
#include <aether/console.h>
#include <aether/ambus.h>
#include <aether/string.h>
#include <aether/syscall.h>

#define CONNECT_TIMEOUT UINT64_C(1000000000)

/* The terminals this server has prepared: those whose view of the process table
 * has been made and is published to. */
struct terminal_slot {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_terminal *terminal;
};
#define TERMINAL_CHUNK 8U
static struct session_pool terminal_pool = {.live = NULL,
                                            .free = NULL,
                                            .table = NULL,
                                            .table_capacity = 0,
                                            .next_id = 0,
                                            .id_limit = (size_t)-1,
                                            .element_size =
                                                sizeof(struct terminal_slot),
                                            .chunk = TERMINAL_CHUNK,
                                            .live_count = 0};
static aether_handle_t queue;
static uintptr_t queue_mapping;
static aether_handle_t management_bus;
static uint32_t page_size;
static _Atomic uint64_t next_tag = 1;
/* Which process rows are owed to the terminals, one bit per slot. */
static _Atomic uint64_t dirty_processes[(POSIX_PROCESS_LIMIT + 63) / 64];
static atomic_bool dirty;
static struct posix_terminal *response_terminal;
static struct aether_message response;
static uint64_t response_deadline;

_Static_assert(sizeof(struct aether_terminal_process) == 64,
               "terminal process ABI");

void posix_terminal_changed(struct posix_process *process) {
    uint64_t mask = UINT64_C(1) << (process->slot % 64);
    atomic_fetch_or_explicit(&dirty_processes[process->slot / 64], mask,
                             memory_order_release);
    atomic_store_explicit(&dirty, true, memory_order_release);
}

static size_t route_size(void) {
    return sizeof(struct aether_terminal_route) +
           POSIX_PROCESS_LIMIT * sizeof(struct aether_terminal_process);
}

int posix_terminal_init(uint32_t page, aether_handle_t management) {
    if (page < route_size() || page > POSIX_MAPPING_STRIDE)
        return AETHER_NOT_SUPPORTED;
    page_size = page;
    management_bus = management;
    int64_t created = aether_queue_create(64);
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

static struct posix_terminal *active_terminal(struct posix_terminal *backend) {
    struct posix_terminal *active = posix_vt_terminal(0);
    return active != NULL && active->backend == backend ? active : backend;
}

static struct posix_terminal *input_terminal(struct posix_terminal *backend,
                                             struct posix_terminal *active) {
    return active->session != 0 ? active : backend;
}

/* Publish the rows whose bits `changed` has set, or every row when `changed` is
 * null -- which is what a terminal that has just been made needs, since nothing
 * has been published to it at all. */
static void publish_rows(struct posix_terminal *backend,
                         const uint64_t *changed) {
    struct aether_terminal_route *view = backend->view;
    if (view == NULL)
        return;
    struct posix_terminal *active = active_terminal(backend);
    struct posix_terminal *terminal = input_terminal(backend, active);
    uint32_t session = terminal->session;
    atomic_fetch_add_explicit(&view->sequence, 1, memory_order_acq_rel);
    atomic_thread_fence(memory_order_release);
    if (backend->routed != terminal ||
        atomic_load_explicit(&view->session, memory_order_relaxed) != session) {
        backend->routed = terminal;
        atomic_fetch_add_explicit(&view->epoch, 1, memory_order_relaxed);
        changed = NULL;
    }
    atomic_store_explicit(&view->session, session, memory_order_relaxed);
    atomic_store_explicit(&view->foreground, terminal->foreground,
                          memory_order_relaxed);
    struct aether_terminal_process *entries =
        (void *)((unsigned char *)view + view->process_offset);
    for (size_t index = 0; index < POSIX_PROCESS_LIMIT; ++index) {
        if (changed != NULL &&
            (changed[index / 64] & (UINT64_C(1) << (index % 64))) == 0)
            continue;
        /* A slot past the table may have a bit only if it once held a process,
         * and a slot that never held one has none -- but the table is read
         * through, so the bound is checked rather than trusted. */
        struct posix_process *process =
            index < posix_process_capacity ? posix_processes[index] : NULL;
        bool live = process != NULL && process->pid != 0 &&
                    process->state == AETHER_POSIX_RUNNING;
        uint32_t access = 0;
        if (live) {
            bool configure =
                posix_capable(process, AETHER_POSIX_CAP_SYS_TTY_CONFIG);
            for (size_t descriptor = 0; descriptor < AETHER_POSIX_FD_LIMIT;
                 ++descriptor) {
                struct posix_description *description =
                    process->descriptors[descriptor].description;
                if (description == NULL ||
                    description->kind != POSIX_DESCRIPTION_TERMINAL ||
                    description->terminal == NULL ||
                    posix_terminal_backend(description->terminal) != backend)
                    continue;
                if (configure)
                    access |= AETHER_TERMINAL_ACCESS_CONTROL;
                if (description->terminal != backend &&
                    description->terminal != active)
                    continue;
                bool session_access = session == 0 || process->sid == session;
                if (description->terminal == terminal && session_access &&
                    (description->status & AETHER_POSIX_READ) != 0)
                    access |= AETHER_TERMINAL_ACCESS_READ;
                if (session == 0 || (description->terminal == terminal &&
                                     (terminal == backend || session_access)))
                    access |= AETHER_TERMINAL_ACCESS_CONTROL;
                if ((description->status & AETHER_POSIX_WRITE) != 0)
                    access |= AETHER_TERMINAL_ACCESS_WRITE;
            }
        }
        struct aether_terminal_process *entry = &entries[index];
        atomic_store_explicit(&entry->program,
                              live ? process->sender_program : 0,
                              memory_order_relaxed);
        atomic_store_explicit(&entry->session, live ? process->sid : 0,
                              memory_order_relaxed);
        atomic_store_explicit(&entry->group, live ? process->pgid : 0,
                              memory_order_relaxed);
        atomic_store_explicit(&entry->access, access, memory_order_relaxed);
        atomic_store_explicit(&entry->flags,
                              live && process->terminal == terminal &&
                                      process->sid == session
                                  ? AETHER_TERMINAL_CONTROLLED
                                  : 0,
                              memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&view->sequence, 1, memory_order_release);
}

void posix_terminal_publish(struct posix_terminal *terminal) {
    ulock_lock(&terminal_pool.lock);
    publish_rows(posix_terminal_backend(terminal), NULL);
    ulock_unlock(&terminal_pool.lock);
}

void posix_terminal_flush(void) {
    uint64_t changed[(POSIX_PROCESS_LIMIT + 63) / 64];
    /* A concurrent publisher must finish before this caller can reply. */
    ulock_lock(&terminal_pool.lock);
    if (!atomic_exchange_explicit(&dirty, false, memory_order_acquire)) {
        ulock_unlock(&terminal_pool.lock);
        return;
    }
    unsigned int cleared = 0;
    for (size_t word = 0; word < sizeof(changed) / sizeof(changed[0]); ++word) {
        /* An empty word needs no cache-line write. */
        changed[word] =
            atomic_load_explicit(&dirty_processes[word], memory_order_acquire);
        if (changed[word] != 0)
            changed[word] = atomic_exchange_explicit(&dirty_processes[word], 0,
                                                     memory_order_acquire);
        cleared += (unsigned int)__builtin_popcountll(changed[word]);
    }
    if (cleared == 0) {
        ulock_unlock(&terminal_pool.lock);
        return;
    }
    /* The walk holds the pool's lock for its length. */
    for (struct session_link *link = terminal_pool.live; link != NULL;
         link = link->next)
        publish_rows(((struct terminal_slot *)link)->terminal, changed);
    ulock_unlock(&terminal_pool.lock);
}

static int prepare(struct posix_terminal *terminal) {
    struct terminal_slot *slot = NULL;
    /* The slot this finds, or claims, is held for the length of the room being
     * made: making it is a kernel call and a mapping, and a terminal closed
     * while they are running would otherwise have its slot given back and
     * handed out again underneath the failure paths below. */
    ulock_lock(&terminal_pool.lock);
    for (struct session_link *link = terminal_pool.live; link != NULL;
         link = link->next) {
        struct terminal_slot *candidate = (struct terminal_slot *)link;
        if (candidate->terminal == terminal) {
            slot = candidate;
            break;
        }
    }
    ulock_unlock(&terminal_pool.lock);
    if (slot == NULL) {
        size_t id = 0;
        slot = session_pool_acquire(&terminal_pool, &id);
        if (slot == NULL)
            return AETHER_LIMIT;
        slot->terminal = terminal;
    }
    /* A reference of this call's own, taken whichever way the slot was come by.
     */
    session_pool_hold(&terminal_pool, slot);
    /* A terminal that already has a view is one whose room was made on an
     * earlier connect, so there is nothing left to do for it. */
    if (terminal->view != NULL) {
        session_pool_put(&terminal_pool, slot);
        return AETHER_OK;
    }
    /* The room could not be made, so the terminal is not prepared after all and
     * gives its slot back: the only way to be here with a view still to make is
     * to have just taken the slot, so releasing it leaves no half-made entry
     * behind. */
    int64_t memory =
        aether_memory_create(page_size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0) {
        session_pool_release(&terminal_pool, slot);
        session_pool_put(&terminal_pool, slot);
        return (int)memory;
    }
    int64_t address = aether_map_any(0, (uint64_t)memory, 0, page_size,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        session_pool_release(&terminal_pool, slot);
        session_pool_put(&terminal_pool, slot);
        return (int)address;
    }
    terminal->memory = (uint64_t)memory;
    terminal->view = (void *)(uintptr_t)address;
    terminal->view->version = AETHER_TERMINAL_ROUTE_VERSION;
    terminal->view->size = (uint32_t)route_size();
    terminal->view->process_count = POSIX_PROCESS_LIMIT;
    terminal->view->process_size = sizeof(struct aether_terminal_process);
    terminal->view->process_offset = sizeof(*terminal->view);
    posix_terminal_publish(terminal);
    session_pool_put(&terminal_pool, slot);
    return AETHER_OK;
}

static void disconnect(struct posix_terminal *terminal) {
    if (response_terminal == terminal)
        response_terminal = NULL;
    if (terminal->reply != 0) {
        (void)aether_channel_close(terminal->reply);
        (void)aether_destroy_handle(terminal->reply);
    }
    if (terminal->channel != 0)
        (void)aether_destroy_handle(terminal->channel);
    terminal->reply = 0;
    terminal->channel = 0;
    terminal->tag = 0;
    terminal->connecting = 0;
}

void posix_terminal_observe(struct aether_queue_wait *wait) {
    const struct aether_queue_header *header = (void *)queue_mapping;
    *wait = (struct aether_queue_wait){queue, aether_queue_sequence(header)};
}

static void receive_event(struct posix_terminal *backend,
                          const struct aether_completion *completion) {
    struct aether_terminal_event event;
    memcpy(&event, completion->control, sizeof(event));
    const struct posix_terminal *terminal =
        input_terminal(backend, active_terminal(backend));
    if (completion->cookie != 0 ||
        event.epoch !=
            atomic_load_explicit(&backend->view->epoch, memory_order_acquire) ||
        event.session == 0 || event.session != terminal->session ||
        event.group == 0 || event.kind < AETHER_TERMINAL_INTERRUPT ||
        event.kind > AETHER_TERMINAL_WINDOW)
        return;
    if (event.reserved[0] != 0 || event.reserved[1] != 0 ||
        event.reserved[2] != 0 || event.program != 0 || event.thread != 0 ||
        event.token != 0 || event.status != 0)
        return;
    if (!posix_group_exists(event.group, event.session))
        return;
    static const unsigned int signals[] = {0, 2, 3, 20, 28};
    posix_signal_group(event.group, signals[event.kind]);
}

static int background_access(struct posix_terminal *backend,
                             const struct aether_terminal_event *event) {
    struct posix_process *process = posix_find_sender(event->program);
    if (process == NULL)
        return AETHER_DENIED;
    const struct posix_terminal *terminal =
        input_terminal(backend, active_terminal(backend));
    if (event->epoch !=
            atomic_load_explicit(&backend->view->epoch, memory_order_acquire) ||
        event->session != terminal->session || process->terminal != terminal ||
        process->sid != event->session || process->pgid != event->group ||
        process->pgid == terminal->foreground)
        return AETHER_BUSY;
    bool reading = event->kind == AETHER_TERMINAL_BACKGROUND_READ;
    unsigned int signal = reading ? 21 : 22;
    bool suppressed;
    int result =
        posix_signal_suppressed(process, event->thread, signal, &suppressed);
    if (result != AETHER_OK)
        return AETHER_DENIED;
    if (suppressed)
        return reading ? AETHER_TERMINAL_IO_ERROR : AETHER_OK;
    if (posix_group_orphaned(process->pgid))
        return AETHER_TERMINAL_IO_ERROR;
    posix_signal_group(process->pgid, signal);
    return AETHER_TERMINAL_JOB_RETRY;
}

static void receive_access(struct posix_terminal *terminal,
                           const struct aether_completion *completion) {
    struct aether_terminal_event event;
    memcpy(&event, completion->control, sizeof(event));
    if (terminal->connecting != 0 || completion->cookie != 0 ||
        event.program == 0 || event.thread == 0 || event.token == 0 ||
        event.reserved[0] != 0 || event.reserved[1] != 0 ||
        event.reserved[2] != 0 || event.status != 0)
        return;
    event.status = background_access(terminal, &event);
    event.kind = AETHER_TERMINAL_ACCESS_RESULT;
    response = (struct aether_message){.control_length = sizeof(event)};
    memcpy(response.control, &event, sizeof(event));
    response_terminal = terminal;
    response_deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + CONNECT_TIMEOUT;
}

bool posix_terminal_poll(void) {
    bool work = false;
    for (size_t budget = 0; budget < 64; ++budget) {
        if (response_terminal != NULL) {
            posix_terminal_flush();
            int result =
                aether_channel_send(response_terminal->channel, &response);
            if (result == AETHER_BUSY &&
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) <
                    response_deadline)
                break;
            if (result != AETHER_OK) {
                response_terminal->error = result;
                disconnect(response_terminal);
            }
            response_terminal = NULL;
            work = true;
        }
        struct aether_completion completion;
        aether_handle_t capability;
        if (aether_queue_receive(queue, (void *)queue_mapping, &completion,
                                 &capability) != AETHER_OK)
            break;
        work = true;
        /* What the walk reads out of a slot is the terminal the slot points at,
         * and the terminal is not the slot: it belongs to the layer that opened
         * it, and the slot is only where this table keeps the pointer. */
        struct posix_terminal *terminal = NULL;
        ulock_lock(&terminal_pool.lock);
        for (struct session_link *link = terminal_pool.live; link != NULL;
             link = link->next) {
            struct posix_terminal *candidate =
                ((struct terminal_slot *)link)->terminal;
            if (candidate->tag != 0 && candidate->tag == completion.tag) {
                terminal = candidate;
                break;
            }
        }
        ulock_unlock(&terminal_pool.lock);
        if (terminal != NULL &&
            completion.control_length == AETHER_IPC_CONTROL_SIZE &&
            completion.offset == 0 && completion.length == 0) {
            uint32_t version;
            memcpy(&version, completion.control, sizeof(version));
            if (version == AETHER_TERMINAL_EVENT_VERSION && capability == 0 &&
                completion.flags == 0) {
                struct aether_terminal_event event;
                memcpy(&event, completion.control, sizeof(event));
                if (event.kind == AETHER_TERMINAL_BACKGROUND_READ ||
                    event.kind == AETHER_TERMINAL_BACKGROUND_WRITE)
                    receive_access(terminal, &completion);
                else
                    receive_event(terminal, &completion);
            } else {
                struct aether_console_control control;
                int result = aether_console_decode(&completion, &control);
                if (result == AETHER_OK &&
                    (control.flags != 0 || control.length != 0))
                    result = AETHER_INVALID;
                if (result == AETHER_OK && terminal->connecting == 1 &&
                    completion.cookie == 1 &&
                    control.operation == AETHER_CONSOLE_CONNECT) {
                    result = control.status;
                    if (result == AETHER_OK) {
                        if (capability == 0 ||
                            completion.flags != AETHER_COMPLETION_CHANNEL) {
                            result = AETHER_INVALID;
                        } else {
                            terminal->channel = capability;
                            capability = 0;
                            terminal->connecting = 2;
                        }
                    }
                } else if (result == AETHER_OK && terminal->connecting == 3 &&
                           completion.cookie == 2 && capability == 0 &&
                           completion.flags == 0 &&
                           control.operation == AETHER_CONSOLE_BIND_TERMINAL) {
                    result = control.status;
                    if (result == AETHER_OK)
                        terminal->connecting = 0;
                } else {
                    result = AETHER_INVALID;
                }
                if (result != AETHER_OK) {
                    terminal->error = result;
                    disconnect(terminal);
                }
            }
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
    }
    return work;
}

static int connect_terminal(struct posix_terminal *terminal,
                            aether_handle_t endpoint) {
    int result = prepare(terminal);
    if (result != AETHER_OK)
        return result;
    if (next_tag == UINT64_MAX)
        return AETHER_LIMIT;
    terminal->tag = next_tag++;
    int64_t reply = aether_channel_create_tagged(queue, terminal->tag);
    if (reply < 0)
        return (int)reply;
    terminal->reply = (uint64_t)reply;
    terminal->error = AETHER_OK;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + CONNECT_TIMEOUT;
    /* Set before sending: another service turn may take the reply. */
    terminal->connecting = 1;
    do {
        result = aether_console_connect(
            endpoint, terminal->reply,
            AETHER_CONSOLE_READABLE | AETHER_CONSOLE_WRITABLE, 1);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    while (result == AETHER_OK && terminal->connecting != 0) {
        struct aether_queue_wait wait;
        posix_terminal_observe(&wait);
        bool work = posix_terminal_poll();
        result = terminal->error;
        if (result == AETHER_OK && terminal->connecting == 2) {
            terminal->connecting = 3;
            result = aether_console_request(
                terminal->channel, AETHER_CONSOLE_BIND_TERMINAL,
                terminal->memory, 0, (uint32_t)route_size(), 0, 2);
            if (result == AETHER_BUSY) {
                terminal->connecting = 2;
                result = AETHER_OK;
            }
        }
        if (result != AETHER_OK || terminal->connecting == 0)
            break;
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now >= deadline) {
            result = AETHER_TIMED_OUT;
            break;
        }
        if (!work)
            (void)aether_wait_queues(&wait, 1,
                                     now + UINT64_C(1000000) < deadline
                                         ? now + UINT64_C(1000000)
                                         : deadline);
    }
    if (result != AETHER_OK)
        disconnect(terminal);
    return result;
}

int posix_terminal_connect(struct posix_terminal *terminal,
                           const char *service) {
    if (terminal->channel != 0 && terminal->connecting == 0 &&
        terminal->error == AETHER_OK &&
        aether_channel_status(terminal->channel) == AETHER_OK)
        return AETHER_OK;
    disconnect(terminal);
    if (management_bus == 0)
        return AETHER_DENIED;
    int64_t endpoint = ambus_resolve(management_bus, service, CONNECT_TIMEOUT);
    if (endpoint < 0)
        return (int)endpoint;
    int result = connect_terminal(terminal, (uint64_t)endpoint);
    (void)aether_destroy_handle((uint64_t)endpoint);
    return result;
}
