#ifndef KERNEL_SCHEDULER_H
#define KERNEL_SCHEDULER_H

#include <kernel/spinlock.h>

struct thread;
struct cpu;
struct arch_frame;
struct wait_source;

/* Scheduling levels, most urgent first. */
#define SCHED_LEVELS 4

/* The processor-time a turn is worth, by level. */
#define SCHED_SLICE_URGENT_NS UINT64_C(2000000)
#define SCHED_SLICE_NORMAL_NS UINT64_C(6000000)
#define SCHED_SLICE_BATCH_NS UINT64_C(20000000)

/* How often the timer interrupts a processor, and with it the only moment at
 * which a turn can end. */
#define SCHED_TICK_HZ 1000

/* How long a ready thread may wait before it is taken whatever its level. */
#define SCHED_BOOST_NS UINT64_C(30000000)

/* How often a processor looks at the others to see whether the work has
 * gathered on one of them, and how far out of balance two processors have to be
 * before moving a thread between them is worth what the move costs. */
#define SCHED_BALANCE_NS UINT64_C(50000000)
#define SCHED_BALANCE_SLACK 25

struct run_queue {
    struct spinlock lock;
    /* One list per level, each in arrival order. */
    struct thread *head[SCHED_LEVELS];
    struct thread *tail[SCHED_LEVELS];
    struct thread *current;
    uint64_t current_slice_ns;
    /* Ready threads, and what they add up to. */
    atomic_uint load;
    atomic_uint_fast64_t weight;
    /* When this processor last looked at the others. */
    uint64_t balanced_ns;
    uint64_t switches;
};

struct cpu *scheduler_choose_cpu(uint32_t affinity);
void scheduler_place_thread(struct thread *thread);
void scheduler_thread_init(struct thread *thread);
void scheduler_idle(void);
void scheduler_exception(struct arch_frame *frame);
void scheduler_tick(void);
void scheduler_yield(void);
void scheduler_note_ipc(void);
bool scheduler_can_poll(const struct wait_source *source);
void scheduler_kick_all(void);
bool scheduler_program_quiescent(const struct thread *anchor);
bool scheduler_thread_active(struct thread *thread);
int scheduler_wait_begin(struct thread *thread, bool poll);
void scheduler_wait_wake(struct thread *thread, int result);
void scheduler_wait_cancel(struct thread *thread, int result);
struct thread *thread_current(void);

#endif
