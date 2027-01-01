// SPDX-License-Identifier: GPL-2.0-only

#include "nmt/mallocTracker.hpp"
#include "runtime/arguments.hpp"
#include "runtime/globals.hpp"
#include "runtime/os.hpp"
#include "runtime/perfMemory.hpp"
#include "services/attachListener.hpp"
#include "utilities/defaultStream.hpp"
#include "utilities/permitForbiddenFunctions.hpp"

extern "C" {
#include <aether/syscall.h>
}

void os::exit(int status) { permit_forbidden_function::exit(status); }
void os::_exit(int status) { aether_program_exit(status); }

void os::shutdown() {
    perfMemory_exit();
    AttachListener::abort();
    ostream_abort();
    if (auto hook = Arguments::abort_hook())
        hook();
}

void os::abort(bool, const void *, const void *) {
    shutdown();
    os::_exit(EXIT_FAILURE);
}

void os::die() { os::_exit(EXIT_FAILURE); }

bool os::have_special_privileges() {
    // Startup capabilities are already filtered by the launcher.
    return false;
}

bool os::getTimesSecs(double *, double *, double *) { return false; }
int os::loadavg(double *, int) { return -1; }
size_t os::rss() { return 0; }

bool os::can_trim_native_heap() { return false; }
bool os::trim_native_heap(size_change_t *) { return false; }

int os::fork_and_exec(const char *) {
    // Aether has native execution, but no default shell command language.
    return aether_c_error(AETHER_NOT_SUPPORTED);
}

bool os::signal_thread(Thread *, int, const char *) { return false; }
int os::get_signal_number(const char *) { return -1; }
void os::run_periodic_checks(outputStream *) {}

void os::set_native_thread_name(const char *) {}

int os::java_to_os_priority[CriticalPriority + 1] = {
    NoPriority,  1,
    2,           3,
    4,           NormPriority,
    6,           7,
    8,           NearMaxPriority,
    MaxPriority, CriticalPriority};

OSReturn os::set_native_priority(Thread *, int) {
    return UseThreadPriorities && ThreadPriorityPolicy != 0 ? OS_ERR : OS_OK;
}

OSReturn os::get_native_priority(const Thread *, int *priority) {
    *priority = java_to_os_priority[NormPriority];
    return OS_OK;
}

void os::os_exception_wrapper(java_call_t call, JavaValue *result,
                              const methodHandle &method,
                              JavaCallArguments *args, JavaThread *thread) {
    call(result, method, args, thread);
}
