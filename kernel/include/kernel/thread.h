#ifndef KERNEL_THREAD_H
#define KERNEL_THREAD_H

#include <arch/thread.h>
#include <aether/thread.h>
#include <kernel/resource.h>
#include <kernel/address_space.h>
#include <kernel/handle.h>

struct cpu;
struct program;
struct wait_group;

struct program_snapshot {
    struct program_snapshot *next;
    struct address_space *space;
    struct handle_space *handles;
    struct program *program;
    bool was_paused;
};

struct thread {
    struct resource resource;
    struct aether_registers registers;
    _Atomic(struct cpu *) cpu;
    atomic_uint state;
    struct program *program;
    struct program *group;
    struct wait_group *wait;
    struct thread *program_next;
    struct thread *program_previous;
    struct thread *queue_next;
    struct thread *queue_previous;
    uint64_t identifier;
    uint64_t runtime_ns;
    uint64_t started_ns;
    uint64_t switches;
    uint64_t syndrome;
    uint64_t fault_address;
    int64_t exit_code;
    uint32_t exit_reason;
    uint32_t affinity;
    uint32_t scheduler_policy;
    uint32_t scheduler_priority;
    uint64_t rr_remaining_ns;
    uint64_t demand_ns;
    uint64_t ipc_rate;
    /* What this thread adds to the queue it is in, fixed at the moment it is
     * queued so that what the queue adds and what it later subtracts are the
     * same number even though the measurement it comes from keeps changing. */
    uint64_t weight;
    uint32_t ipc_turn;
    uint32_t ipc_peer_cpu;
    /* When this thread was put on the queue it is on, so that the queue can
     * tell how long each of its threads has been waiting. */
    uint64_t queued_ns;
    bool service;
    /* This thread sits ahead of the ordinary tail of its queue because it was
     * woken into work rather than turned loose to run. */
    bool front_queued;
    bool abort_notified;
    bool wait_result_pending;
    bool wait_keeps_registers;
    bool wait_poll;
    bool snapshot_active;
    bool restore_pending;
    bool interrupt_wait_pending;
    /* This thread's saved context is not safe to restore yet. */
    bool switching;
    atomic_bool interrupt_pending;
    uint64_t interrupt_entry;
    uint64_t interrupt_gate;
    uint64_t fault_entry;
    uint64_t fault_stack;
    uint64_t fault_stack_size;
    struct arch_thread arch;
    int wait_result;
};

struct thread *thread_create(struct address_space *space,
                             struct handle_space *handles,
                             const struct aether_thread_options *options,
                             int *error);
struct thread *thread_clone(struct thread *source, int *error);
int thread_snapshot_begin(struct thread *thread,
                          struct aether_registers *registers);
int thread_snapshot_end(struct thread *thread);
int thread_get_registers(struct thread *thread,
                         struct aether_registers *registers);
int thread_set_registers(struct thread *thread,
                         const struct aether_registers *registers);
int thread_get_info(struct thread *thread, struct aether_thread_info *info);
int thread_set_tls(uint64_t pointer);
int thread_block(struct thread *thread);
int thread_unblock(struct thread *thread);
int thread_interrupt(struct thread *thread);
int thread_interrupt_configure(uint64_t entry, uint64_t gate);
int thread_fault_configure(uint64_t entry, uint64_t stack, uint64_t size);
int thread_context_restore(const struct aether_registers *registers);
bool thread_interrupt_prepare(struct thread *thread);
void thread_stop(struct thread *thread, enum aether_exit_reason reason,
                 int64_t code);
/* Stop this thread for an access it may not make. `status` is what it died of,
 * which is `AETHER_NO_MEMORY` when the fault was a page there was no memory to
 * make and `AETHER_FAULT` for every access that was simply not one to make. */
void thread_fault_current(uint64_t syndrome, uint64_t address, uint64_t pc,
                          int64_t status);
void thread_panic_current(int64_t code);
void program_exit_current(enum aether_exit_reason reason, int64_t code);
int program_stop(struct thread *anchor, enum aether_exit_reason reason,
                 int64_t code);
int program_get_info(struct thread *anchor, struct aether_program_info *info);
uint64_t thread_program_identifier(const struct thread *thread);
bool program_paused(const struct thread *thread);
uint64_t program_syscall_gateway(const struct thread *thread);
int program_set_syscall_gateway(struct thread *thread, uint64_t entry);
int program_seccomp_install(struct thread *thread, const void *instructions,
                            size_t length);
int program_seccomp_inherit(struct thread *source, struct thread *destination);
int program_seccomp_set_no_new_privs(struct thread *thread);
uint32_t program_seccomp(struct thread *thread, uint32_t number,
                         const uint64_t arguments[6], uint32_t audit_arch,
                         uint64_t instruction_pointer);
bool program_seccomp_apply(struct thread *thread, uint32_t number,
                           const uint64_t arguments[6], uint32_t audit_arch,
                           uint64_t instruction_pointer, int64_t *result);
int program_seccomp_mode(struct thread *thread);
void program_mark_bootstrap(struct thread *thread);
bool program_is_bootstrap(const struct thread *thread);
int program_set_paused(struct thread *anchor, bool paused);
struct thread *program_thread(struct thread *anchor, uint64_t identifier,
                              int *error);
struct thread *program_thread_at(struct thread *anchor, uint64_t index,
                                 int *error);
struct address_space *thread_address_space(const struct thread *thread);
struct handle_space *thread_handle_space(const struct thread *thread);
int program_attach(struct thread *thread, struct address_space *space,
                   struct handle_space *handles);
void program_detach(struct thread *thread);
void program_release(struct thread *thread);
uint64_t program_runtime_ns(const struct program *program);
uint64_t program_ipc_calls(const struct program *program);
size_t program_placement(const struct program *program, size_t cpu);
void program_account(struct thread *thread, uint64_t runtime_ns,
                     uint64_t ipc_calls);
void program_placement_move(struct thread *thread, size_t from, size_t to);
int program_snapshot_begin(struct thread *thread,
                           struct program_snapshot *snapshot);
void program_snapshot_end(struct program_snapshot *snapshot);

#endif
