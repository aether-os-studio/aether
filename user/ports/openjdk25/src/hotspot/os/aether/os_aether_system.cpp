// SPDX-License-Identifier: GPL-2.0-only

#include "aetherParkPermit.hpp"
#include "gc/shared/gc_globals.hpp"
#include "jvmtifiles/jvmti.h"
#include "runtime/os.hpp"
#include "utilities/debug.hpp"

extern "C" {
#include <aether/syscall.h>
}

static jlong initial_time;

static bool read_info(aether_kernel_info &info) {
    return aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) ==
           sizeof(info);
}

void os::init() {
    aether_kernel_info info;
    guarantee(read_info(info) && info.page_size != 0 && info.cpu_count != 0,
              "Aether kernel information unavailable");
    OSInfo::set_vm_page_size(info.page_size);
    OSInfo::set_vm_allocation_granularity(info.page_size);
    _page_sizes.add(info.page_size);
    set_processor_count(info.cpu_count);
    initial_time = javaTimeNanos();
}

size_t os::vm_min_address() { return vm_page_size(); }

physical_memory_size_type os::physical_memory() {
    aether_kernel_info info;
    return read_info(info) ? info.total_pages * info.page_size : 0;
}

bool os::available_memory(physical_memory_size_type &value) {
    return free_memory(value);
}

bool os::free_memory(physical_memory_size_type &value) {
    aether_kernel_info info;
    if (!read_info(info)) {
        return false;
    }
    value = info.available_pages * info.page_size;
    return true;
}

int os::active_processor_count() {
    if (ActiveProcessorCount > 0) {
        return ActiveProcessorCount;
    }
    aether_kernel_info info;
    return read_info(info) ? info.online_cpu_count : processor_count();
}

uint os::processor_id() {
    struct aether_thread_info info;
    return aether_thread_info(AETHER_CURRENT_THREAD, &info) == AETHER_OK
               ? info.cpu
               : 0;
}

static jlong realtime_nanos() {
    const int64_t now = aether_clock(AETHER_CLOCK_REALTIME);
    return now >= 0 ? now : aether_clock(AETHER_CLOCK_MONOTONIC);
}

jlong os::javaTimeMillis() {
    return realtime_nanos() / NANOUNITS_PER_MILLIUNIT;
}

void os::javaTimeSystemUTC(jlong &seconds, jlong &nanos) {
    const jlong now = realtime_nanos();
    seconds = now / NANOSECS_PER_SEC;
    nanos = now % NANOSECS_PER_SEC;
}

jlong os::javaTimeNanos() { return aether_clock(AETHER_CLOCK_MONOTONIC); }

void os::javaTimeNanos_info(jvmtiTimerInfo *info) {
    info->max_value = all_bits_jlong;
    info->may_skip_backward = false;
    info->may_skip_forward = false;
    info->kind = JVMTI_TIMER_ELAPSED;
}

jlong os::elapsed_counter() { return javaTimeNanos() - initial_time; }
jlong os::elapsed_frequency() { return NANOSECS_PER_SEC; }
double os::elapsedTime() {
    return static_cast<double>(elapsed_counter()) / elapsed_frequency();
}

void os::naked_yield() { aether_yield(); }

static void sleep_until(uint64_t deadline) {
    int64_t result;
    do {
        result = aether_call6(AETHER_SYS_WAIT_SOURCES, 0, 0, deadline, 0, 0, 0);
    } while (result == AETHER_INTERRUPTED);
}

void os::naked_short_sleep(jlong millis) {
    if (millis <= 0)
        naked_yield();
    else
        sleep_until(aether_deadline_after_ms(static_cast<uint64_t>(millis)));
}

void os::naked_short_nanosleep(jlong nanos) {
    if (nanos <= 0)
        naked_yield();
    else
        sleep_until(aether_deadline_after_ns(static_cast<uint64_t>(nanos)));
}

void os::infinite_sleep() {
    for (;;) {
        sleep_until(UINT64_MAX - 1);
    }
}

struct tm *os::gmtime_pd(const time_t *seconds, struct tm *result) {
    return aether_c_utc(*seconds, result);
}

struct tm *os::localtime_pd(const time_t *seconds, struct tm *result) {
    return aether_c_utc(*seconds, result);
}
