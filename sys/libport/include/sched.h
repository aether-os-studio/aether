#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <aether/thread.h>

#define SCHED_OTHER AETHER_SCHED_OTHER
#define SCHED_FIFO AETHER_SCHED_FIFO
#define SCHED_RR AETHER_SCHED_RR
struct sched_param {
    int sched_priority;
};

int sched_yield(void);
int sched_get_priority_min(int policy);
int sched_get_priority_max(int policy);
#define CPU_SETSIZE 1024
typedef struct {
    uint64_t bits[CPU_SETSIZE / 64];
} cpu_set_t;
#define CPU_ZERO(set) memset((set), 0, sizeof(*(set)))
#define CPU_SET(cpu, set)                                                      \
    ((set)->bits[(cpu) / 64] |= UINT64_C(1) << ((cpu) % 64))
#define CPU_ISSET(cpu, set) (((set)->bits[(cpu) / 64] >> ((cpu) % 64)) & 1U)
int sched_getaffinity(pid_t, size_t, cpu_set_t *);
int sched_setaffinity(pid_t, size_t, const cpu_set_t *);
