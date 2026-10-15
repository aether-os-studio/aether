#ifndef AETHER_TEST_H
#define AETHER_TEST_H

#include <kernel/base.h>
#include "ktest.h"

#ifndef CONFIG_SELFTEST
#define CONFIG_SELFTEST 0
#endif

#if CONFIG_SELFTEST
int arch_probe_read8(const void *address, uint8_t *value);
int arch_probe_write8(void *address, uint8_t value);
bool arch_memory_test(void);
uint64_t arch_test_entry_stack(uint64_t top);
void selftest_ipi(void);
void selftest_reschedule(void);
bool selftest_resources_prepare(void);
bool selftest_resources_cpu(void);
void selftest_resources_release(void);
void selftest_user_start(void);
enum ktest_status selftest_user_poll(void);
#else
static inline void selftest_ipi(void) {}
static inline void selftest_reschedule(void) {}
#endif

#endif
