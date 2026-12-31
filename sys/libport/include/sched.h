#pragma once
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
