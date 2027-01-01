// SPDX-License-Identifier: GPL-2.0-only

#include "aetherVirtualMemory.hpp"
#include "jvmtifiles/jvmti.h"
#include "runtime/globals.hpp"
#include "runtime/javaThread.hpp"
#include "runtime/os.hpp"
#include "runtime/osThread.hpp"
#include "runtime/thread.hpp"
#include "utilities/align.hpp"
#include "utilities/debug.hpp"

extern "C" {
#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/syscall.h>
}

#include <aether/lock.h>

size_t os::_java_thread_min_stack_allowed = 40 * K;
size_t os::_compiler_thread_min_stack_allowed = 48 * K;
size_t os::_vm_internal_thread_min_stack_allowed = (48 DEBUG_ONLY(+4)) * K;
size_t os::_os_min_stack_allowed = 0;

static ulock retired_lock{};
static AetherParkPermit retired_work;
static OSThread *retired;
static aether_handle_t reaper;

static bool startup_stack(address *top, size_t *length) {
    const aether_bootstrap *boot = aether_entry_bootstrap();
    if (boot == nullptr || boot->auxv == 0)
        return false;
    const auto *pair = reinterpret_cast<const uintptr_t *>(boot->auxv);
    uintptr_t bottom = 0;
    size_t size = 0;
    for (; pair[0] != 0; pair += 2) {
        if (pair[0] == AETHER_AT_STACK_BASE)
            bottom = pair[1];
        else if (pair[0] == AETHER_AT_STACK_SIZE)
            size = pair[1];
    }
    if (bottom == 0 || size == 0 || size > UINTPTR_MAX - bottom)
        return false;
    const uintptr_t here =
        reinterpret_cast<uintptr_t>(os::current_stack_pointer());
    if (here < bottom || here - bottom >= size)
        return false;
    *top = reinterpret_cast<address>(bottom + size);
    *length = size;
    return true;
}

void os::current_stack_base_and_size(address *top, size_t *size) {
    Thread *self = Thread::current_or_null();
    OSThread *native = self == nullptr ? nullptr : self->osthread();
    if (native != nullptr && native->_stack != nullptr) {
        *top = reinterpret_cast<address>(native->_stack + native->_stack_size);
        *size = native->_stack_size;
    } else {
        uintptr_t bottom;
        if (aether_c_thread_stack(&bottom, size) == AETHER_OK) {
            *top = reinterpret_cast<address>(bottom + *size);
        } else if (!startup_stack(top, size)) {
            *top = nullptr;
            *size = 0;
        }
    }
}

bool os::is_primordial_thread() {
    address top;
    size_t size;
    return startup_stack(&top, &size);
}

static char *allocate_stack(size_t size) {
    const size_t guard = os::vm_page_size();
    if (size == 0 || size > SIZE_MAX - guard)
        return nullptr;
    char *start = AetherVirtualMemory::reserve(guard + size);
    if (start == nullptr)
        return nullptr;
    if (AetherVirtualMemory::commit(start + guard, size, false) != AETHER_OK) {
        AetherVirtualMemory::release(start, guard + size);
        return nullptr;
    }
    return start + guard;
}

static void release_stack(char *stack, size_t size) {
    if (stack != nullptr) {
        const size_t guard = os::vm_page_size();
        guarantee(AetherVirtualMemory::release(stack - guard, guard + size) ==
                      AETHER_OK,
                  "could not release Aether thread stack");
    }
}

static int64_t create_native_thread(void (*entry)(uint64_t), uint64_t argument,
                                    char *stack, size_t size) {
    aether_thread_options options{};
    options.entry = reinterpret_cast<uintptr_t>(entry);
    options.stack =
        aether_thread_entry_stack(reinterpret_cast<uintptr_t>(stack) + size);
    options.argument = argument;
    options.cpu = AETHER_CPU_ANY;
    return aether_thread_create(&options);
}

static void wait_for_permit(AetherParkPermit &permit) {
    int status;
    do {
        status = permit.wait(UINT64_MAX);
    } while (status == AETHER_INTERRUPTED);
    guarantee(status == AETHER_OK, "Aether thread handshake failed: %d",
              status);
}

OSThread::~OSThread() {
    assert(_fault_stack == nullptr, "fault handler still installed");
    if (_handle != AETHER_INVALID_HANDLE)
        aether_destroy_handle(_handle);
    // A running thread's execution reference is released by the reaper.
    release_stack(_stack, _stack_size);
}

void OSThread::retain() {
    __atomic_add_fetch(&_references, 1, __ATOMIC_RELAXED);
}

void OSThread::release() {
    if (__atomic_sub_fetch(&_references, 1, __ATOMIC_ACQ_REL) == 0)
        delete this;
}

void OSThread::reap(uint64_t argument) {
    aether_c_thread state{};
    guarantee(aether_c_thread_enter(&state) == AETHER_OK,
              "could not initialize Aether thread storage");
    for (;;) {
        wait_for_permit(retired_work);
        ulock_lock(&retired_lock);
        OSThread *list = retired;
        retired = nullptr;
        ulock_unlock(&retired_lock);
        while (list != nullptr) {
            OSThread *thread = list;
            list = thread->_next_retired;
            int status;
            do {
                status = aether_wait_thread(thread->_handle, UINT64_MAX);
            } while (status == AETHER_INTERRUPTED);
            guarantee(status == AETHER_OK,
                      "could not wait for Aether thread exit: %d", status);
            release_stack(thread->_stack, thread->_stack_size);
            thread->_stack = nullptr;
            thread->release();
        }
    }
}

void OSThread::enter(uint64_t thread_pointer) {
    auto *thread = reinterpret_cast<Thread *>(thread_pointer);
    OSThread *native = thread->osthread();
    aether_c_thread state{};
    if (aether_c_thread_enter(&state) == AETHER_OK) {
        thread->initialize_thread_current();
        thread->record_stack_base_and_size();
        native->_setup_ok = native->install_fault_handler(native->_stack_size);
    }
    native->_ready.signal();
    if (native->_setup_ok) {
        wait_for_permit(native->_start);
        if (!native->_cancel)
            thread->call_run();
    }
    // call_run may delete the Thread. The OSThread's execution reference
    // keeps the interrupt gate and stack metadata alive until after exit.
    native->remove_fault_handler();
    ThreadLocalStorage::set_thread(nullptr);
    aether_c_thread_leave();
    ulock_lock(&retired_lock);
    native->_next_retired = retired;
    retired = native;
    ulock_unlock(&retired_lock);
    retired_work.signal();
    aether_thread_exit(AETHER_OK);
}

jint os::init_2() {
    DEBUG_ONLY(os::set_mutex_init_done();)
    if (set_minimum_stack_sizes() != JNI_OK)
        return JNI_ERR;
    if (reaper == AETHER_INVALID_HANDLE) {
        const size_t size = MAX2(static_cast<size_t>(VMThreadStackSize) * K,
                                 _vm_internal_thread_min_stack_allowed);
        const size_t stack_size = align_up_vm_page_size(size);
        char *stack = allocate_stack(stack_size);
        if (stack == nullptr)
            return JNI_ENOMEM;
        const int64_t created =
            create_native_thread(OSThread::reap, 0, stack, stack_size);
        if (created < 0) {
            release_stack(stack, stack_size);
            return JNI_ENOMEM;
        }
        const auto handle = static_cast<aether_handle_t>(created);
        if (aether_unblock_thread(handle) != AETHER_OK) {
            aether_destroy_handle(handle);
            release_stack(stack, stack_size);
            return JNI_ERR;
        }
        reaper = handle;
    }
    return JNI_OK;
}

bool os::create_thread(Thread *thread, ThreadType type, size_t requested) {
    size_t minimum = _vm_internal_thread_min_stack_allowed;
    size_t default_size = static_cast<size_t>(VMThreadStackSize) * K;
    if (type == java_thread) {
        minimum = _java_thread_min_stack_allowed;
        default_size = JavaThread::stack_size_at_create();
    } else if (type == compiler_thread) {
        minimum = _compiler_thread_min_stack_allowed;
        default_size = static_cast<size_t>(CompilerThreadStackSize) * K;
    }
    const size_t size =
        MAX2(requested == 0 ? default_size : requested, minimum);
    if (size > SIZE_MAX - (vm_page_size() - 1))
        return false;
    const size_t stack_size = align_up_vm_page_size(size);
    char *stack = allocate_stack(stack_size);
    if (stack == nullptr)
        return false;
    OSThread *native = new (std::nothrow) OSThread(0, 0, stack, stack_size);
    if (native == nullptr) {
        release_stack(stack, stack_size);
        return false;
    }
    const int64_t created = create_native_thread(
        OSThread::enter, reinterpret_cast<uintptr_t>(thread), stack,
        stack_size);
    if (created < 0) {
        native->release();
        return false;
    }
    native->_handle = static_cast<aether_handle_t>(created);
    struct aether_thread_info info;
    if (aether_thread_info(native->_handle, &info) != AETHER_OK) {
        native->release();
        return false;
    }
    native->_id = info.identifier;
    native->set_state(INITIALIZED);
    native->retain();
    thread->set_osthread(native);
    if (aether_unblock_thread(native->_handle) != AETHER_OK) {
        thread->set_osthread(nullptr);
        native->release();
        native->release();
        return false;
    }
    wait_for_permit(native->_ready);
    if (!native->_setup_ok) {
        thread->set_osthread(nullptr);
        native->release();
        return false;
    }
    return true;
}

bool os::create_main_thread(JavaThread *thread) {
    return create_attached_thread(thread);
}

bool os::create_attached_thread(JavaThread *thread) {
    if (thread->stack_size() == 0)
        return false;
    struct aether_thread_info info;
    if (aether_thread_info(AETHER_CURRENT_THREAD, &info) != AETHER_OK)
        return false;
    int64_t created =
        aether_program_thread(AETHER_CURRENT_THREAD, info.identifier);
    if (created < 0)
        return false;
    const auto handle = static_cast<aether_handle_t>(created);
    OSThread *native = new (std::nothrow) OSThread(info.identifier, handle);
    if (native == nullptr) {
        aether_destroy_handle(handle);
        return false;
    }
    thread->set_osthread(native);
    if (!native->install_fault_handler(thread->stack_size())) {
        thread->set_osthread(nullptr);
        native->release();
        return false;
    }
    native->set_state(RUNNABLE);
    return true;
}

void os::pd_start_thread(Thread *thread) {
    OSThread *native = thread->osthread();
    native->_started = true;
    native->_start.signal();
}

void os::free_thread(OSThread *native) {
    Thread *self = Thread::current_or_null();
    if (self != nullptr && self->osthread() == native) {
        native->remove_fault_handler();
        self->set_osthread(nullptr);
    }
    if (!native->_started && native->_stack != nullptr) {
        native->_cancel = true;
        native->_start.signal();
    }
    native->release();
}

intx os::current_thread_id() {
    struct aether_thread_info info;
    return aether_thread_info(AETHER_CURRENT_THREAD, &info) == AETHER_OK
               ? static_cast<intx>(info.identifier)
               : 0;
}

int os::current_process_id() {
    struct aether_program_info info;
    return aether_program_info(AETHER_CURRENT_THREAD, &info) == AETHER_OK
               ? static_cast<int>(info.identifier)
               : 0;
}

static jlong runtime_ns(aether_handle_t handle) {
    struct aether_thread_info info;
    return aether_thread_info(handle, &info) == AETHER_OK
               ? static_cast<jlong>(info.runtime_ns)
               : -1;
}

jlong os::current_thread_cpu_time() {
    return runtime_ns(AETHER_CURRENT_THREAD);
}
jlong os::current_thread_cpu_time(bool user_sys_cpu_time) {
    return current_thread_cpu_time();
}

jlong os::thread_cpu_time(Thread *thread) {
    OSThread *native = thread->osthread();
    return native == nullptr ? -1 : runtime_ns(native->handle());
}

jlong os::thread_cpu_time(Thread *thread, bool user_sys_cpu_time) {
    return thread_cpu_time(thread);
}
bool os::is_thread_cpu_time_supported() { return true; }
bool os::supports_vtime() { return true; }
double os::elapsedVTime() {
    return static_cast<double>(current_thread_cpu_time()) / NANOSECS_PER_SEC;
}

void os::thread_cpu_time_info(jvmtiTimerInfo *info) {
    info->max_value = all_bits_jlong;
    info->may_skip_backward = false;
    info->may_skip_forward = false;
    info->kind = JVMTI_TIMER_TOTAL_CPU;
}

void os::current_thread_cpu_time_info(jvmtiTimerInfo *info) {
    thread_cpu_time_info(info);
}
