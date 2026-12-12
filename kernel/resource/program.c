#include <kernel/thread.h>
#include <kernel/scheduler.h>
#include <kernel/cpu.h>
#include <kernel/heap.h>
#include <aether/syscall.h>

#define ABORT_BATCH 32
#define SECCOMP_INSTRUCTION_LIMIT 4096U
#define SECCOMP_PATH_LIMIT 32768U
#define SECCOMP_FILTER_OVERHEAD 4U

struct seccomp_instruction {
    uint16_t code;
    uint8_t jump_true;
    uint8_t jump_false;
    uint32_t value;
};

struct seccomp_data {
    int32_t number;
    uint32_t architecture;
    uint64_t instruction_pointer;
    uint64_t arguments[6];
};

struct program_seccomp_filter {
    _Atomic uint32_t references;
    struct program_seccomp_filter *previous;
    uint16_t length;
    struct seccomp_instruction instructions[];
};

_Static_assert(sizeof(struct seccomp_data) == 64, "Seccomp filter data size");
_Static_assert(sizeof(struct seccomp_instruction) == 8,
               "Seccomp filter instruction size");

#define SECCOMP_BPF_CLASS(code) ((code) & 0x07U)
#define SECCOMP_BPF_SIZE(code) ((code) & 0x18U)
#define SECCOMP_BPF_MODE(code) ((code) & 0xe0U)
#define SECCOMP_BPF_OP(code) ((code) & 0xf0U)
#define SECCOMP_BPF_SOURCE_X (1U << 3)
#define SECCOMP_BPF_LD 0x00U
#define SECCOMP_BPF_LDX 0x01U
#define SECCOMP_BPF_ST 0x02U
#define SECCOMP_BPF_STX 0x03U
#define SECCOMP_BPF_ALU 0x04U
#define SECCOMP_BPF_JMP 0x05U
#define SECCOMP_BPF_RET 0x06U
#define SECCOMP_BPF_MISC 0x07U
#define SECCOMP_BPF_W 0x00U
#define SECCOMP_BPF_IMM 0x00U
#define SECCOMP_BPF_ABS 0x20U
#define SECCOMP_BPF_MEM 0x60U
#define SECCOMP_BPF_LEN 0x80U
#define SECCOMP_BPF_ADD 0x00U
#define SECCOMP_BPF_SUB 0x10U
#define SECCOMP_BPF_MUL 0x20U
#define SECCOMP_BPF_DIV 0x30U
#define SECCOMP_BPF_OR 0x40U
#define SECCOMP_BPF_AND 0x50U
#define SECCOMP_BPF_LSH 0x60U
#define SECCOMP_BPF_RSH 0x70U
#define SECCOMP_BPF_NEG 0x80U
#define SECCOMP_BPF_MOD 0x90U
#define SECCOMP_BPF_XOR 0xa0U
#define SECCOMP_BPF_JA 0x00U
#define SECCOMP_BPF_JEQ 0x10U
#define SECCOMP_BPF_JGT 0x20U
#define SECCOMP_BPF_JGE 0x30U
#define SECCOMP_BPF_JSET 0x40U
#define SECCOMP_BPF_TAX 0x00U
#define SECCOMP_BPF_TXA 0x80U

struct program {
    struct program *next;
    struct address_space *space;
    struct handle_space *handles;
    struct thread *threads;
    size_t members;
    size_t references;
    uint64_t identifier;
    int64_t exit_code;
    uint32_t exit_reason;
    bool aborted;
    bool bootstrap;
    atomic_bool paused;
    atomic_uint_fast64_t syscall_gateway;
    _Atomic(struct program_seccomp_filter *) seccomp_filters;
    unsigned int seccomp_cost;
    bool no_new_privs;
    atomic_uint_fast64_t runtime_ns;
    atomic_uint_fast64_t ipc_calls;
    atomic_uint *placement;
};

static struct program *programs;
static struct program_snapshot *snapshots;
static struct spinlock program_lock;
static uint64_t next_identifier = 1;

static void unlink_program(struct program *program) {
    struct program **link = &programs;
    while (*link != program)
        link = &(*link)->next;
    *link = program->next;
}

int program_attach(struct thread *thread, struct address_space *space,
                   struct handle_space *handles) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    for (struct program_snapshot *snapshot = snapshots; snapshot != NULL;
         snapshot = snapshot->next) {
        if (snapshot->space == space || snapshot->handles == handles) {
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_BUSY;
        }
    }
    struct program *program = programs;
    while (program != NULL &&
           (program->space != space || program->handles != handles))
        program = program->next;
    if (program != NULL && program->aborted) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_CLOSED;
    }
    if (program != NULL && program->references == SIZE_MAX) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_LIMIT;
    }
    if (program == NULL) {
        if (next_identifier == UINT64_MAX) {
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_LIMIT;
        }
        program = heap_alloc(sizeof(*program));
        if (program == NULL) {
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_NO_MEMORY;
        }
        program->placement =
            heap_alloc(cpu_count() * sizeof(*program->placement));
        if (program->placement == NULL) {
            (void)heap_free(program);
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_NO_MEMORY;
        }
        if (!resource_get(address_space_resource(space))) {
            (void)heap_free(program->placement);
            (void)heap_free(program);
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_LIMIT;
        }
        if (!resource_get(handle_space_resource(handles))) {
            resource_put(address_space_resource(space));
            (void)heap_free(program->placement);
            (void)heap_free(program);
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_LIMIT;
        }
        program->space = space;
        program->bootstrap = false;
        atomic_init(&program->seccomp_filters, NULL);
        program->seccomp_cost = 0;
        program->no_new_privs = false;
        atomic_init(&program->paused, false);
        atomic_init(&program->syscall_gateway, 0);
        atomic_init(&program->runtime_ns, 0);
        atomic_init(&program->ipc_calls, 0);
        for (size_t index = 0; index < cpu_count(); ++index)
            atomic_init(&program->placement[index], 0);
        program->handles = handles;
        program->identifier = next_identifier++;
        program->next = programs;
        programs = program;
    }
    thread->program = program;
    thread->group = program;
    ++program->references;
    /* The thread was placed before this program was known, which is what makes
     * the count here the first one rather than a correction: a program's
     * threads are spread as they arrive, and this is the arrival. */
    atomic_fetch_add_explicit(
        &program->placement
             [atomic_load_explicit(&thread->cpu, memory_order_relaxed)->index],
        1, memory_order_relaxed);
    thread->program_next = program->threads;
    if (program->threads != NULL)
        program->threads->program_previous = thread;
    program->threads = thread;
    ++program->members;
    spin_unlock_irqrestore(&program_lock, flags);
    return AETHER_OK;
}

uint64_t program_syscall_gateway(const struct thread *thread) {
    return thread->group != NULL
               ? atomic_load_explicit(&thread->group->syscall_gateway,
                                      memory_order_acquire)
               : 0;
}

int program_set_syscall_gateway(struct thread *thread, uint64_t entry) {
    if (thread == NULL || thread->group == NULL ||
        (entry != 0 && !arch_interrupt_entry_valid(entry)))
        return AETHER_INVALID;
    atomic_store_explicit(&thread->group->syscall_gateway, entry,
                          memory_order_release);
    return AETHER_OK;
}

static bool
seccomp_program_valid(const struct seccomp_instruction *instructions,
                      size_t length) {
    if (length == 0 || length > SECCOMP_INSTRUCTION_LIMIT ||
        SECCOMP_BPF_CLASS(instructions[length - 1].code) != SECCOMP_BPF_RET)
        return false;

    for (size_t pc = 0; pc < length; ++pc) {
        const struct seccomp_instruction *instruction = &instructions[pc];
        uint16_t code = instruction->code;
        size_t remaining = length - pc - 1;

        if (code > 0xffU)
            return false;
        switch (SECCOMP_BPF_CLASS(code)) {
        case SECCOMP_BPF_LD:
            if (code == (SECCOMP_BPF_LD | SECCOMP_BPF_W | SECCOMP_BPF_ABS)) {
                if (instruction->value > sizeof(struct seccomp_data) - 4 ||
                    instruction->value % sizeof(uint32_t) != 0)
                    return false;
            } else if (code ==
                           (SECCOMP_BPF_LD | SECCOMP_BPF_W | SECCOMP_BPF_IMM) ||
                       code ==
                           (SECCOMP_BPF_LD | SECCOMP_BPF_W | SECCOMP_BPF_LEN)) {
                /* Immediate value or seccomp_data size. */
            } else if (code ==
                       (SECCOMP_BPF_LD | SECCOMP_BPF_W | SECCOMP_BPF_MEM)) {
                if (instruction->value >= 16)
                    return false;
            } else {
                return false;
            }
            break;
        case SECCOMP_BPF_LDX:
            if (code == (SECCOMP_BPF_LDX | SECCOMP_BPF_W | SECCOMP_BPF_IMM) ||
                code == (SECCOMP_BPF_LDX | SECCOMP_BPF_W | SECCOMP_BPF_LEN)) {
                /* Immediate value or seccomp_data size. */
            } else if (code ==
                       (SECCOMP_BPF_LDX | SECCOMP_BPF_W | SECCOMP_BPF_MEM)) {
                if (instruction->value >= 16)
                    return false;
            } else {
                return false;
            }
            break;
        case SECCOMP_BPF_ST:
        case SECCOMP_BPF_STX:
            if (code != SECCOMP_BPF_CLASS(code) || instruction->value >= 16)
                return false;
            break;
        case SECCOMP_BPF_ALU: {
            uint16_t operation = code & 0xf0U;
            bool source_x = (code & SECCOMP_BPF_SOURCE_X) != 0;
            switch (operation) {
            case SECCOMP_BPF_ADD:
            case SECCOMP_BPF_SUB:
            case SECCOMP_BPF_MUL:
            case SECCOMP_BPF_OR:
            case SECCOMP_BPF_AND:
            case SECCOMP_BPF_LSH:
            case SECCOMP_BPF_RSH:
            case SECCOMP_BPF_XOR:
                break;
            case SECCOMP_BPF_DIV:
            case SECCOMP_BPF_MOD:
                if (!source_x && instruction->value == 0)
                    return false;
                break;
            case SECCOMP_BPF_NEG:
                if (source_x)
                    return false;
                break;
            default:
                return false;
            }
            break;
        }
        case SECCOMP_BPF_JMP: {
            uint16_t operation = code & 0xf0U;
            if (code == (SECCOMP_BPF_JMP | SECCOMP_BPF_JA)) {
                if (instruction->value >= remaining)
                    return false;
            } else if (operation == SECCOMP_BPF_JEQ ||
                       operation == SECCOMP_BPF_JGT ||
                       operation == SECCOMP_BPF_JGE ||
                       operation == SECCOMP_BPF_JSET) {
                if (remaining == 0 || instruction->jump_true >= remaining ||
                    instruction->jump_false >= remaining)
                    return false;
            } else {
                return false;
            }
            break;
        }
        case SECCOMP_BPF_RET:
            if (code != (SECCOMP_BPF_RET | 0x00U) &&
                code != (SECCOMP_BPF_RET | 0x10U))
                return false;
            break;
        case SECCOMP_BPF_MISC:
            if (code != (SECCOMP_BPF_MISC | SECCOMP_BPF_TAX) &&
                code != (SECCOMP_BPF_MISC | SECCOMP_BPF_TXA))
                return false;
            break;
        default:
            return false;
        }
    }
    return true;
}

static uint32_t seccomp_filter_run(const struct program_seccomp_filter *filter,
                                   const struct seccomp_data *data) {
    uint32_t accumulator = 0;
    uint32_t index = 0;
    uint32_t scratch[16] = {0};

    for (size_t pc = 0; pc < filter->length; ++pc) {
        const struct seccomp_instruction *instruction =
            &filter->instructions[pc];
        uint16_t code = instruction->code;
        uint32_t value = instruction->value;

        switch (SECCOMP_BPF_CLASS(code)) {
        case SECCOMP_BPF_LD:
            if (code == (SECCOMP_BPF_LD | SECCOMP_BPF_W | SECCOMP_BPF_ABS)) {
                memcpy(&accumulator, (const uint8_t *)data + value,
                       sizeof(accumulator));
            } else if (code ==
                       (SECCOMP_BPF_LD | SECCOMP_BPF_W | SECCOMP_BPF_MEM)) {
                accumulator = scratch[value];
            } else if (code ==
                       (SECCOMP_BPF_LD | SECCOMP_BPF_W | SECCOMP_BPF_LEN)) {
                accumulator = sizeof(*data);
            } else {
                accumulator = value;
            }
            break;
        case SECCOMP_BPF_LDX:
            if (code == (SECCOMP_BPF_LDX | SECCOMP_BPF_W | SECCOMP_BPF_MEM)) {
                index = scratch[value];
            } else if (code ==
                       (SECCOMP_BPF_LDX | SECCOMP_BPF_W | SECCOMP_BPF_LEN)) {
                index = sizeof(*data);
            } else {
                index = value;
            }
            break;
        case SECCOMP_BPF_ST:
            scratch[value] = accumulator;
            break;
        case SECCOMP_BPF_STX:
            scratch[value] = index;
            break;
        case SECCOMP_BPF_ALU: {
            uint32_t operand =
                (code & SECCOMP_BPF_SOURCE_X) != 0 ? index : value;
            switch (code & 0xf0U) {
            case SECCOMP_BPF_ADD:
                accumulator += operand;
                break;
            case SECCOMP_BPF_SUB:
                accumulator -= operand;
                break;
            case SECCOMP_BPF_MUL:
                accumulator *= operand;
                break;
            case SECCOMP_BPF_DIV:
                accumulator = operand == 0 ? 0 : accumulator / operand;
                break;
            case SECCOMP_BPF_OR:
                accumulator |= operand;
                break;
            case SECCOMP_BPF_AND:
                accumulator &= operand;
                break;
            case SECCOMP_BPF_LSH:
                accumulator = operand >= 32 ? 0 : accumulator << operand;
                break;
            case SECCOMP_BPF_RSH:
                accumulator = operand >= 32 ? 0 : accumulator >> operand;
                break;
            case SECCOMP_BPF_NEG:
                accumulator = 0U - accumulator;
                break;
            case SECCOMP_BPF_MOD:
                accumulator = operand == 0 ? 0 : accumulator % operand;
                break;
            case SECCOMP_BPF_XOR:
                accumulator ^= operand;
                break;
            }
            break;
        }
        case SECCOMP_BPF_JMP: {
            uint16_t operation = code & 0xf0U;
            if (operation == SECCOMP_BPF_JA) {
                pc += value;
                break;
            }
            uint32_t operand =
                (code & SECCOMP_BPF_SOURCE_X) != 0 ? index : value;
            bool take = operation == SECCOMP_BPF_JEQ   ? accumulator == operand
                        : operation == SECCOMP_BPF_JGT ? accumulator > operand
                        : operation == SECCOMP_BPF_JGE
                            ? accumulator >= operand
                            : (accumulator & operand) != 0;
            pc += take ? instruction->jump_true : instruction->jump_false;
            break;
        }
        case SECCOMP_BPF_RET:
            return (code & 0x10U) != 0 ? accumulator : value;
        case SECCOMP_BPF_MISC:
            if ((code & 0xf0U) == SECCOMP_BPF_TAX)
                index = accumulator;
            else
                accumulator = index;
            break;
        }
    }
    return AETHER_SECCOMP_RET_KILL_PROCESS;
}

static unsigned int seccomp_action_priority(uint32_t action) {
    switch (action & 0xffff0000U) {
    case AETHER_SECCOMP_RET_KILL_PROCESS:
        return 0;
    case AETHER_SECCOMP_RET_KILL_THREAD:
        return 1;
    case AETHER_SECCOMP_RET_TRAP:
        return 2;
    case AETHER_SECCOMP_RET_ERRNO:
        return 3;
    case AETHER_SECCOMP_RET_TRACE:
        return 4;
    case AETHER_SECCOMP_RET_LOG:
        return 5;
    case AETHER_SECCOMP_RET_ALLOW:
        return 6;
    default:
        return 0;
    }
}

static bool seccomp_action_valid(uint32_t action) {
    switch (action & 0xffff0000U) {
    case AETHER_SECCOMP_RET_KILL_PROCESS:
    case AETHER_SECCOMP_RET_KILL_THREAD:
    case AETHER_SECCOMP_RET_TRAP:
    case AETHER_SECCOMP_RET_ERRNO:
    case AETHER_SECCOMP_RET_TRACE:
    case AETHER_SECCOMP_RET_LOG:
    case AETHER_SECCOMP_RET_ALLOW:
        return true;
    default:
        return false;
    }
}

static void seccomp_filter_get(struct program_seccomp_filter *filter) {
    if (filter != NULL)
        atomic_fetch_add_explicit(&filter->references, 1, memory_order_relaxed);
}

static void seccomp_filter_put(struct program_seccomp_filter *filter) {
    while (filter != NULL &&
           atomic_fetch_sub_explicit(&filter->references, 1,
                                     memory_order_acq_rel) == 1) {
        struct program_seccomp_filter *previous = filter->previous;
        (void)heap_free(filter);
        filter = previous;
    }
}

/* Filters only add restrictions, cannot be removed, and are inherited by
 * every thread, forked program, and exec replacement. */
int program_seccomp_install(struct thread *thread, const void *instructions,
                            size_t length) {
    if (thread == NULL || thread->group == NULL || instructions == NULL ||
        length == 0 || length > SECCOMP_INSTRUCTION_LIMIT ||
        length > (SIZE_MAX - sizeof(struct program_seccomp_filter)) /
                     sizeof(struct seccomp_instruction))
        return AETHER_INVALID;

    size_t size = sizeof(struct program_seccomp_filter) +
                  length * sizeof(struct seccomp_instruction);
    struct program_seccomp_filter *filter = heap_alloc(size);
    if (filter == NULL)
        return AETHER_NO_MEMORY;
    atomic_init(&filter->references, 1);
    filter->previous = NULL;
    filter->length = (uint16_t)length;
    memcpy(filter->instructions, instructions,
           length * sizeof(struct seccomp_instruction));
    if (!seccomp_program_valid(filter->instructions, length)) {
        (void)heap_free(filter);
        return AETHER_INVALID;
    }

    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = thread->group;
    if (program == NULL) {
        spin_unlock_irqrestore(&program_lock, flags);
        seccomp_filter_put(filter);
        return AETHER_CLOSED;
    }
    struct program_seccomp_filter *previous =
        atomic_load_explicit(&program->seccomp_filters, memory_order_relaxed);
    unsigned int cost = (unsigned int)length + program->seccomp_cost;
    if (previous != NULL)
        cost += SECCOMP_FILTER_OVERHEAD;
    if (cost > SECCOMP_PATH_LIMIT) {
        spin_unlock_irqrestore(&program_lock, flags);
        (void)heap_free(filter);
        return AETHER_LIMIT;
    }
    filter->previous = previous;
    program->seccomp_cost = cost;
    atomic_store_explicit(&program->seccomp_filters, filter,
                          memory_order_release);
    spin_unlock_irqrestore(&program_lock, flags);
    return AETHER_OK;
}

int program_seccomp_inherit(struct thread *source, struct thread *destination) {
    if (source == NULL || destination == NULL || source->group == NULL ||
        destination->group == NULL)
        return AETHER_INVALID;
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *parent = source->group;
    struct program *child = destination->group;
    if (parent == child) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_OK;
    }
    struct program_seccomp_filter *filter =
        atomic_load_explicit(&parent->seccomp_filters, memory_order_relaxed);
    if (filter != NULL && atomic_load_explicit(&child->seccomp_filters,
                                               memory_order_relaxed) != NULL) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_BUSY;
    }
    if (filter != NULL) {
        seccomp_filter_get(filter);
        child->seccomp_cost = parent->seccomp_cost;
        atomic_store_explicit(&child->seccomp_filters, filter,
                              memory_order_release);
    }
    child->no_new_privs |= parent->no_new_privs;
    spin_unlock_irqrestore(&program_lock, flags);
    return AETHER_OK;
}

int program_seccomp_set_no_new_privs(struct thread *thread) {
    if (thread == NULL || thread->group == NULL)
        return AETHER_INVALID;
    uint64_t flags = spin_lock_irqsave(&program_lock);
    thread->group->no_new_privs = true;
    spin_unlock_irqrestore(&program_lock, flags);
    return AETHER_OK;
}

uint32_t program_seccomp(struct thread *thread, uint32_t number,
                         const uint64_t arguments[6], uint32_t audit_arch,
                         uint64_t instruction_pointer) {
    /* The thread owns a group reference. Installing a filter only prepends to
     * the immutable chain, which is released with the group. */
    struct program_seccomp_filter *filter =
        thread->group != NULL
            ? atomic_load_explicit(&thread->group->seccomp_filters,
                                   memory_order_acquire)
            : NULL;
    if (filter == NULL)
        return AETHER_SECCOMP_RET_ALLOW;

    struct seccomp_data data = {
        .number = (int32_t)number,
        .architecture = audit_arch,
        .instruction_pointer = instruction_pointer,
    };
    memcpy(data.arguments, arguments, sizeof(data.arguments));

    uint32_t selected = AETHER_SECCOMP_RET_ALLOW;
    unsigned int priority = seccomp_action_priority(selected);
    for (; filter != NULL; filter = filter->previous) {
        uint32_t action = seccomp_filter_run(filter, &data);
        if (!seccomp_action_valid(action))
            action = AETHER_SECCOMP_RET_KILL_PROCESS;
        unsigned int candidate = seccomp_action_priority(action);
        if (candidate < priority) {
            selected = action;
            priority = candidate;
        }
    }
    return selected;
}

bool program_seccomp_apply(struct thread *thread, uint32_t number,
                           const uint64_t arguments[6], uint32_t audit_arch,
                           uint64_t instruction_pointer, int64_t *result) {
    uint32_t action = program_seccomp(thread, number, arguments, audit_arch,
                                      instruction_pointer);
    uint32_t kind = action & 0xffff0000U;
    switch (kind) {
    case AETHER_SECCOMP_RET_ALLOW:
    case AETHER_SECCOMP_RET_LOG:
        return false;
    case AETHER_SECCOMP_RET_ERRNO:
        *result = -(int64_t)MIN(action & 0xffffU, AETHER_SECCOMP_ERRNO_MAX);
        return true;
    case AETHER_SECCOMP_RET_TRACE:
        *result = -38;
        return true;
    case AETHER_SECCOMP_RET_TRAP:
        *result = -38;
        return true;
    case AETHER_SECCOMP_RET_KILL_THREAD:
        *result = -38;
        thread_stop(thread, AETHER_EXIT_FAULT, AETHER_DENIED);
        return true;
    case AETHER_SECCOMP_RET_KILL_PROCESS:
    default:
        *result = -38;
        program_exit_current(AETHER_EXIT_FAULT, AETHER_DENIED);
        return true;
    }
}

int program_seccomp_mode(struct thread *thread) {
    if (thread == NULL || thread->group == NULL)
        return 0;
    return atomic_load_explicit(&thread->group->seccomp_filters,
                                memory_order_acquire) != NULL
               ? 2
               : 0;
}

int program_snapshot_begin(struct thread *thread,
                           struct program_snapshot *snapshot) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *source = thread->program;
    int result = AETHER_OK;
    if (source == NULL || source->aborted)
        result = AETHER_CLOSED;
    else if (source->references == SIZE_MAX)
        result = AETHER_LIMIT;
    if (result == AETHER_OK) {
        for (struct program *program = programs; program != NULL;
             program = program->next) {
            if (program != source && (program->space == source->space ||
                                      program->handles == source->handles)) {
                result = AETHER_BUSY;
                break;
            }
        }
    }
    if (result == AETHER_OK) {
        for (struct program_snapshot *other = snapshots; other != NULL;
             other = other->next) {
            if (other->space == source->space ||
                other->handles == source->handles) {
                result = AETHER_BUSY;
                break;
            }
        }
    }
    if (result == AETHER_OK) {
        if (!resource_get(address_space_resource(source->space))) {
            result = AETHER_LIMIT;
        } else if (!resource_get(handle_space_resource(source->handles))) {
            resource_put(address_space_resource(source->space));
            result = AETHER_LIMIT;
        } else {
            *snapshot = (struct program_snapshot){
                .next = snapshots,
                .space = source->space,
                .handles = source->handles,
                .program = source,
                .was_paused = atomic_load_explicit(&source->paused,
                                                   memory_order_relaxed)};
            ++source->references;
            atomic_store_explicit(&source->paused, true, memory_order_release);
            snapshots = snapshot;
        }
    }
    spin_unlock_irqrestore(&program_lock, flags);
    if (result == AETHER_OK) {
        /* The snapshot blocks new threads from attaching. */
        scheduler_kick_all();
        uint64_t deadline = arch_time_ns() + UINT64_C(100000000);
        while (!scheduler_program_quiescent(thread)) {
            if (arch_time_ns() >= deadline) {
                program_snapshot_end(snapshot);
                return AETHER_BUSY;
            }
            arch_relax();
        }
    }
    return result;
}

void program_snapshot_end(struct program_snapshot *snapshot) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program_snapshot **link = &snapshots;
    while (*link != NULL && *link != snapshot)
        link = &(*link)->next;
    if (*link == NULL) {
        spin_unlock_irqrestore(&program_lock, flags);
        return;
    }
    *link = snapshot->next;
    struct program *program = snapshot->program;
    atomic_store_explicit(&program->paused, snapshot->was_paused,
                          memory_order_release);
    bool empty = --program->references == 0;
    spin_unlock_irqrestore(&program_lock, flags);
    scheduler_kick_all();
    resource_put(address_space_resource(snapshot->space));
    resource_put(handle_space_resource(snapshot->handles));
    if (empty) {
        (void)heap_free(program->placement);
        (void)heap_free(program);
    }
    *snapshot = (struct program_snapshot){0};
}

void program_detach(struct thread *thread) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = thread->program;
    if (program == NULL) {
        spin_unlock_irqrestore(&program_lock, flags);
        return;
    }
    struct cpu *cpu = atomic_load_explicit(&thread->cpu, memory_order_relaxed);
    if (cpu != NULL && cpu->index < cpu_count())
        atomic_fetch_sub_explicit(&program->placement[cpu->index], 1,
                                  memory_order_relaxed);
    if (thread->program_previous != NULL)
        thread->program_previous->program_next = thread->program_next;
    else
        program->threads = thread->program_next;
    if (thread->program_next != NULL)
        thread->program_next->program_previous = thread->program_previous;
    thread->program = NULL;
    thread->program_next = NULL;
    thread->program_previous = NULL;
    --program->members;
    struct address_space *space = NULL;
    struct handle_space *handles = NULL;
    if (program->members == 0) {
        unlink_program(program);
        space = program->space;
        handles = program->handles;
        program->space = NULL;
        program->handles = NULL;
        if (!program->aborted) {
            program->exit_reason = thread->exit_reason;
            program->exit_code = thread->exit_code;
        }
    }
    spin_unlock_irqrestore(&program_lock, flags);
    if (space != NULL)
        resource_put(address_space_resource(space));
    if (handles != NULL)
        resource_put(handle_space_resource(handles));
}

void program_release(struct thread *thread) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = thread->group;
    thread->group = NULL;
    bool empty = program != NULL && --program->references == 0;
    struct program_seccomp_filter *filters = NULL;
    if (empty) {
        filters = atomic_load_explicit(&program->seccomp_filters,
                                       memory_order_relaxed);
    }
    spin_unlock_irqrestore(&program_lock, flags);
    if (empty) {
        seccomp_filter_put(filters);
        (void)heap_free(program->placement);
        (void)heap_free(program);
    }
}

/* What the scheduler asks a program about itself. */
uint64_t program_runtime_ns(const struct program *program) {
    return program != NULL ? atomic_load_explicit(&program->runtime_ns,
                                                  memory_order_relaxed)
                           : 0;
}

uint64_t program_ipc_calls(const struct program *program) {
    return program != NULL
               ? atomic_load_explicit(&program->ipc_calls, memory_order_relaxed)
               : 0;
}

size_t program_placement(const struct program *program, size_t cpu) {
    if (program == NULL || cpu >= cpu_count())
        return 0;
    return atomic_load_explicit(&program->placement[cpu], memory_order_relaxed);
}

/* Charge a thread's finished turn to the program it belongs to, which is what
 * makes the program's own load add up rather than having to be derived from a
 * list walk that would need a lock the scheduler cannot take. */
void program_account(struct thread *thread, uint64_t runtime_ns,
                     uint64_t ipc_calls) {
    struct program *program = thread->group;
    if (program == NULL)
        return;
    atomic_fetch_add_explicit(&program->runtime_ns, runtime_ns,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&program->ipc_calls, ipc_calls,
                              memory_order_relaxed);
}

/* Move a thread's place in its program's per-processor count. */
void program_placement_move(struct thread *thread, size_t from, size_t to) {
    struct program *program = thread->group;
    if (program == NULL || from == to)
        return;
    if (from < cpu_count())
        atomic_fetch_sub_explicit(&program->placement[from], 1,
                                  memory_order_relaxed);
    if (to < cpu_count())
        atomic_fetch_add_explicit(&program->placement[to], 1,
                                  memory_order_relaxed);
}

uint64_t thread_program_identifier(const struct thread *thread) {
    return thread->group != NULL ? thread->group->identifier : 0;
}

int program_get_info(struct thread *anchor, struct aether_program_info *info) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = anchor->group;
    if (program == NULL) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_CLOSED;
    }
    *info = (struct aether_program_info){
        .identifier = program->identifier,
        .members = program->members,
        .state = program->members == 0 ? AETHER_PROGRAM_DEAD
                 : program->aborted    ? AETHER_PROGRAM_STOPPING
                                       : AETHER_PROGRAM_RUNNING};
    if (info->state == AETHER_PROGRAM_RUNNING &&
        atomic_load_explicit(&program->paused, memory_order_acquire)) {
        info->state = AETHER_PROGRAM_PAUSED;
        for (struct thread *thread = program->threads; thread != NULL;
             thread = thread->program_next) {
            if (scheduler_thread_active(thread)) {
                info->state = AETHER_PROGRAM_PAUSING;
                break;
            }
        }
    }
    if (info->state == AETHER_PROGRAM_DEAD) {
        info->exit_reason = program->exit_reason;
        info->exit_code = program->exit_code;
    }
    spin_unlock_irqrestore(&program_lock, flags);
    return AETHER_OK;
}

bool program_paused(const struct thread *thread) {
    return thread->group != NULL &&
           atomic_load_explicit(&thread->group->paused, memory_order_acquire);
}

void program_mark_bootstrap(struct thread *thread) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    if (thread->group != NULL)
        thread->group->bootstrap = true;
    spin_unlock_irqrestore(&program_lock, flags);
}

bool program_is_bootstrap(const struct thread *thread) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    bool bootstrap = thread->group != NULL && thread->group->bootstrap;
    spin_unlock_irqrestore(&program_lock, flags);
    return bootstrap;
}

int program_set_paused(struct thread *anchor, bool paused) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = anchor->group;
    if (program == NULL || program->members == 0 || program->aborted) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_CLOSED;
    }
    for (struct program_snapshot *snapshot = snapshots; snapshot != NULL;
         snapshot = snapshot->next) {
        if (snapshot->program == program) {
            spin_unlock_irqrestore(&program_lock, flags);
            return AETHER_BUSY;
        }
    }
    atomic_store_explicit(&program->paused, paused, memory_order_release);
    spin_unlock_irqrestore(&program_lock, flags);
    scheduler_kick_all();
    return AETHER_OK;
}

struct address_space *thread_address_space(const struct thread *thread) {
    return thread->program != NULL ? thread->program->space : NULL;
}

struct handle_space *thread_handle_space(const struct thread *thread) {
    return thread->program != NULL ? thread->program->handles : NULL;
}

struct thread *program_thread(struct thread *anchor, uint64_t identifier,
                              int *error) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = anchor->group;
    struct thread *selected = NULL;
    *error = program == NULL || program->members == 0 || program->aborted
                 ? AETHER_CLOSED
                 : AETHER_NOT_FOUND;
    if (*error == AETHER_NOT_FOUND) {
        for (struct thread *thread = program->threads; thread != NULL;
             thread = thread->program_next) {
            if (thread->identifier == identifier) {
                unsigned int state =
                    atomic_load_explicit(&thread->state, memory_order_acquire);
                if (state == AETHER_THREAD_DEAD ||
                    state == AETHER_THREAD_STOPPING)
                    *error = AETHER_CLOSED;
                else if (!resource_get(&thread->resource))
                    *error = AETHER_LIMIT;
                else {
                    selected = thread;
                    *error = AETHER_OK;
                }
                break;
            }
        }
    }
    spin_unlock_irqrestore(&program_lock, flags);
    return selected;
}

struct thread *program_thread_at(struct thread *anchor, uint64_t index,
                                 int *error) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = anchor->group;
    struct thread *selected = NULL;
    *error = program == NULL || program->members == 0 || program->aborted
                 ? AETHER_CLOSED
                 : AETHER_NOT_FOUND;
    if (*error == AETHER_NOT_FOUND) {
        for (struct thread *thread = program->threads; thread != NULL;
             thread = thread->program_next) {
            unsigned int state =
                atomic_load_explicit(&thread->state, memory_order_acquire);
            if (state == AETHER_THREAD_DEAD || state == AETHER_THREAD_STOPPING)
                continue;
            if (index-- != 0)
                continue;
            if (!resource_get(&thread->resource))
                *error = AETHER_LIMIT;
            else {
                selected = thread;
                *error = AETHER_OK;
            }
            break;
        }
    }
    spin_unlock_irqrestore(&program_lock, flags);
    return selected;
}

int program_stop(struct thread *anchor, enum aether_exit_reason reason,
                 int64_t code) {
    uint64_t flags = spin_lock_irqsave(&program_lock);
    struct program *program = anchor->group;
    if (program == NULL || program->members == 0) {
        spin_unlock_irqrestore(&program_lock, flags);
        return AETHER_CLOSED;
    }
    if (!program->aborted) {
        program->exit_reason = reason;
        program->exit_code = code;
    }
    reason = program->exit_reason;
    code = program->exit_code;
    program->aborted = true;
    spin_unlock_irqrestore(&program_lock, flags);
    int result = AETHER_OK;
    for (;;) {
        struct thread *targets[ABORT_BATCH];
        size_t count = 0;
        flags = spin_lock_irqsave(&program_lock);
        for (struct thread *thread = program->threads;
             thread != NULL && count < ABORT_BATCH;
             thread = thread->program_next) {
            if (!thread->abort_notified) {
                if (resource_get(&thread->resource)) {
                    thread->abort_notified = true;
                    targets[count++] = thread;
                } else {
                    result = AETHER_LIMIT;
                    break;
                }
            }
        }
        spin_unlock_irqrestore(&program_lock, flags);
        if (count == 0)
            break;
        for (size_t index = 0; index < count; ++index) {
            thread_stop(targets[index], reason, code);
            resource_put(&targets[index]->resource);
        }
    }
    return result;
}

void program_exit_current(enum aether_exit_reason reason, int64_t code) {
    (void)program_stop(thread_current(), reason, code);
}

void thread_panic_current(int64_t code) {
    program_exit_current(AETHER_EXIT_PANIC, code);
}
