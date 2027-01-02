#ifndef AETHER_THREAD_H
#define AETHER_THREAD_H

#include <aether/types.h>

#define AETHER_CPU_ANY UINT32_MAX
#define AETHER_CURRENT_SPACE AETHER_INVALID_HANDLE
#define AETHER_CURRENT_THREAD AETHER_INVALID_HANDLE
#define AETHER_ID_UNCHANGED UINT32_MAX

struct aether_identity {
    uint32_t uid, gid;
};

enum aether_thread_state {
    AETHER_THREAD_BLOCKED,
    AETHER_THREAD_READY,
    AETHER_THREAD_RUNNING,
    AETHER_THREAD_BLOCKING,
    AETHER_THREAD_STOPPING,
    AETHER_THREAD_DEAD
};

enum aether_exit_reason {
    AETHER_EXIT_NORMAL,
    AETHER_EXIT_HANDLE_CLOSED,
    AETHER_EXIT_FAULT,
    AETHER_EXIT_PANIC,
    AETHER_EXIT_TERMINATED
};

enum aether_program_state {
    AETHER_PROGRAM_RUNNING,
    AETHER_PROGRAM_STOPPING,
    AETHER_PROGRAM_DEAD,
    AETHER_PROGRAM_PAUSING,
    AETHER_PROGRAM_PAUSED
};

struct aether_program_info {
    uint64_t identifier;
    uint64_t members;
    int64_t exit_code;
    uint32_t state;
    uint32_t exit_reason;
    struct aether_identity identity;
};

struct aether_program_sample {
    struct aether_program_info info;
    uint64_t parent;
    uint64_t runtime_ns;
};

enum aether_program_action {
    AETHER_PROGRAM_CHECK,
    AETHER_PROGRAM_TERMINATE,
    AETHER_PROGRAM_PAUSE,
    AETHER_PROGRAM_RESUME
};

struct aether_thread_options {
    aether_handle_t address_space;
    aether_handle_t handle_space;
    uint64_t entry;
    uint64_t stack;
    uint64_t argument;
    uint32_t cpu;
    uint32_t reserved;
    uint64_t tls;
    struct aether_identity identity;
};

/* Reserved option bit: give this thread service wake-up priority. */
#define AETHER_THREAD_SERVICE 1U
#define AETHER_THREAD_IDENTITY 2U

/* Scheduling policies and the real-time priority range. */
#define AETHER_SCHED_OTHER 0U
#define AETHER_SCHED_FIFO 1U
#define AETHER_SCHED_RR 2U
#define AETHER_SCHED_PRIORITY_MIN 1U
#define AETHER_SCHED_PRIORITY_MAX 99U

struct aether_thread_scheduler {
    uint32_t policy;
    uint32_t priority;
};

/* A self snapshot returns AETHER_OK in the caller. Once unblocked, the
 * new thread returns AETHER_THREAD_CLONED with the original result buffer. */
#define AETHER_THREAD_CLONED 1
struct aether_thread_clone_result {
    aether_handle_t thread;
    aether_handle_t address_space;
    aether_handle_t handle_space;
};

/* How much room a thread's vector unit is given, and how it is aligned. */
#define AETHER_VECTOR_STATE_BYTES 2176U
#define AETHER_VECTOR_STATE_ALIGNMENT 64U

struct aether_registers {
    /* On x86_64, general[0..14] hold GPRs, general[15] is user GS base,
       general[16] packs CS, GS, FS and SS, and general[17] packs DS and ES. */
    uint64_t general[31];
    uint64_t stack;
    uint64_t pc;
    uint64_t flags;
    uint64_t tls;
    uint8_t vectors[AETHER_VECTOR_STATE_BYTES]
        __attribute__((aligned(AETHER_VECTOR_STATE_ALIGNMENT)));
    uint32_t floating_control;
    uint32_t floating_status;
};

#define AETHER_X86_SEGMENTS_REGISTER 16
#define AETHER_X86_DATA_SEGMENTS_REGISTER 17

enum aether_x86_register {
    AETHER_X86_RAX,
    AETHER_X86_RBX,
    AETHER_X86_RCX,
    AETHER_X86_RDX,
    AETHER_X86_RSI,
    AETHER_X86_RDI,
    AETHER_X86_RBP,
    AETHER_X86_R8,
    AETHER_X86_R9,
    AETHER_X86_R10,
    AETHER_X86_R11,
    AETHER_X86_R12,
    AETHER_X86_R13,
    AETHER_X86_R14,
    AETHER_X86_R15,
    AETHER_X86_GS_BASE
};

struct aether_thread_info {
    uint64_t identifier;
    uint64_t runtime_ns;
    uint64_t switches;
    int64_t exit_code;
    uint64_t fault_address;
    uint64_t syndrome;
    uint32_t state;
    uint32_t cpu;
    uint32_t exit_reason;
    uint32_t reserved;
};

#endif
