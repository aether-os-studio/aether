#ifndef AETHER_CPU_H
#define AETHER_CPU_H

#include <stdint.h>

/* Architecture-provided polling hint. */
void aether_cpu_relax(void);

/* How many processors are online, cached after the first query. */
uint32_t aether_online_cpus(void);

#endif
