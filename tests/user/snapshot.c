#include <aether/boot.h>
#include <aether/ipc.h>
#include <aether/wait-set.h>
#include <aether/syscall.h>

static volatile unsigned private_value;

/* Exercise the dynamically allocated scheduler links and duplicate detection.
 * The pending message lives at the end of the vector. */
static int queue_set(void) {
    struct uwait_set waits = {0};
    for (size_t i = 0; i < 129; ++i) {
        int64_t queue = aether_queue_create(2);
        if (queue < 0)
            return (int)queue;
        if (uwait_add(&waits, (aether_handle_t)queue, AETHER_QUEUE_WAIT_NEXT))
            return AETHER_NO_MEMORY;
    }
    const uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(5000000);
    if (uwait_until(&waits, deadline) ||
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
        return AETHER_FAULT;

    aether_handle_t last = waits.entries[waits.count - 1].queue;
    int64_t channel = aether_channel_create(last);
    const struct aether_message message = {.cookie = 47};
    if (channel < 0 ||
        aether_channel_send((aether_handle_t)channel, &message) ||
        uwait_until(&waits, AETHER_WAIT_FOREVER) ||
        uwait_add(&waits, last, AETHER_QUEUE_WAIT_NEXT) ||
        uwait_until(&waits, AETHER_WAIT_FOREVER) != AETHER_INVALID)
        return AETHER_FAULT;
    (void)aether_destroy_handle((aether_handle_t)channel);
    --waits.count;
    for (size_t i = 0; i < waits.count; ++i)
        (void)aether_destroy_handle(waits.entries[i].queue);
    uwait_destroy(&waits);
    return AETHER_OK;
}

int aether_main(const struct aether_bootstrap *boot) {
    struct aether_program_info parent, child;
    if (queue_set() || aether_program_info(boot->self, &parent))
        return AETHER_FAULT;
    int64_t memory = aether_memory_create_shared(
        AETHER_PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (int)memory;
    int64_t view =
        aether_map_any(0, (aether_handle_t)memory, 0, AETHER_PAGE_SIZE,
                       AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (view < 0)
        return (int)view;
    uint32_t *word = (void *)(uintptr_t)view;
    int64_t guard = aether_futex_guard(word);
    int64_t second = aether_duplicate_handle((aether_handle_t)guard, 0,
                                             AETHER_RIGHT_DUPLICATE);
    if (guard < 0 || second < 0 ||
        aether_destroy_handle((aether_handle_t)second) ||
        aether_futex_guard((uint32_t *)((char *)word + 1)) != AETHER_INVALID ||
        aether_futex_guard((uint32_t *)&private_value) != AETHER_DENIED ||
        __atomic_load_n(word, __ATOMIC_ACQUIRE))
        return AETHER_FAULT;
    private_value = 7;
    struct aether_thread_clone_result clone = {0};
    int result = aether_thread_clone(boot->self, &clone);
    if (result == AETHER_THREAD_CLONED) {
        aether_channel_fork_child();
        if (clone.thread || private_value != 7 ||
            aether_program_info(boot->self, &child) ||
            child.identifier == parent.identifier)
            return AETHER_FAULT;
        private_value = 19;
        return 23;
    }
    if (result)
        return result;
    /* Both spaces already belong to a different program. A rejected
     * replacement must preserve our original identity and capabilities. */
    if (aether_program_replace(&(struct aether_thread_options){
            .address_space = clone.address_space,
            .handle_space = clone.handle_space,
            .entry = 0x10000,
            .stack = 0x20000,
            .cpu = AETHER_CPU_ANY}) != AETHER_BUSY ||
        aether_destroy_handle((aether_handle_t)guard) ||
        __atomic_load_n(word, __ATOMIC_ACQUIRE))
        return AETHER_FAULT;
    (void)aether_destroy_handle(clone.handle_space);
    (void)aether_destroy_handle(clone.address_space);
    private_value = 3;
    if (aether_unblock_thread(clone.thread))
        return AETHER_FAULT;
    if (aether_wait_programs(&clone.thread, 1, NULL, 0, AETHER_WAIT_FOREVER) ||
        aether_program_info(clone.thread, &child))
        return AETHER_FAULT;
    int status = aether_futex_wait(
        word, 0, (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + 1000000000);
    if ((status && status != AETHER_BUSY) ||
        __atomic_load_n(word, __ATOMIC_ACQUIRE) != 1)
        return AETHER_FAULT;
    (void)aether_unmap(0, (uintptr_t)word, AETHER_PAGE_SIZE);
    (void)aether_destroy_handle((aether_handle_t)memory);
    if (child.state != AETHER_PROGRAM_DEAD ||
        child.exit_reason != AETHER_EXIT_NORMAL || child.exit_code != 23 ||
        private_value != 3)
        return AETHER_FAULT;
    (void)aether_destroy_handle(clone.thread);
    const char ok[] = "snapshot: self, isolated memory and child status passed";
    return aether_log_print(AETHER_LOG_INFO, ok, sizeof(ok) - 1);
}
