#ifndef KERNEL_SCHEDULER_H
#define KERNEL_SCHEDULER_H

#include <kernel/spinlock.h>
#include <aether/thread.h>

struct thread;
struct cpu;
struct arch_frame;
struct wait_source;

/* Ordinary and RR threads use this quantum. FIFO has no time slice. */
#define SCHED_SLICE_NS UINT64_C(1000000)

/* How many wakes in a row may pass an ordinary thread before it is handed the
 * processor regardless, so that a stream of wakes cannot starve it. */
#define SCHED_FRONT_RUN_LIMIT 16U

/* How far down a queue the search for that thread is allowed to go. */
#define SCHED_FRONT_SCAN_LIMIT 1024U

/* How often the timer interrupts a processor, and with it the only moment at
 * which a turn can end. */
#define SCHED_TICK_HZ 1000

/* How often a processor looks at the others to see whether the work has
 * gathered on one of them, and how far out of balance two processors have to be
 * before moving a thread between them is worth what the move costs. */
#define SCHED_BALANCE_NS UINT64_C(50000000)
#define SCHED_BALANCE_SLACK 25

struct run_queue {
    struct spinlock lock;
    struct thread *head;
    struct thread *tail;
    struct thread *current;
    uint64_t current_slice_ns;
    /* Ready threads, and what they add up to. */
    atomic_uint load;
    atomic_uint_fast64_t weight;
    /* When this processor last looked at the others. */
    uint64_t balanced_ns;
    uint32_t wake_streak;
    uint32_t front_picks;
    uint64_t switches;
};

struct cpu *scheduler_choose_cpu(uint32_t affinity);
void scheduler_place_thread(struct thread *thread);
void scheduler_thread_init(struct thread *thread);
void scheduler_idle(void);
/* Let go of the thread this processor has left, which it may do only once it
 * is off the stack that reference frees. */
void scheduler_release_pending(void);
void scheduler_exception(struct arch_frame *frame);
void scheduler_tick(void);
void scheduler_yield(void);
void scheduler_note_ipc(void);
void scheduler_ipc_peer(uint32_t cpu);
bool scheduler_can_poll(const struct wait_source *source);
void scheduler_kick_all(void);
bool scheduler_program_quiescent(const struct thread *anchor);
bool scheduler_thread_active(struct thread *thread);
int scheduler_wait_begin(struct thread *thread, bool poll);
int scheduler_thread_set_policy(struct thread *thread, uint32_t policy,
                                uint32_t priority);
int scheduler_thread_get_policy(struct thread *thread,
                                struct aether_thread_scheduler *scheduler);
void scheduler_wait_wake(struct thread *thread, int result, bool preempt);
void scheduler_wait_cancel(struct thread *thread, int result);
struct thread *thread_current(void);

#endif
