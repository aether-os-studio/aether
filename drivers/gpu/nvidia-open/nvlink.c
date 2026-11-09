#include <aether/format.h>
#include <aether/io.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <nvlink_os.h>
#include <os-interface.h>
#include <stdatomic.h>

struct nvlink_lock {
    struct ulock lock;
    atomic_uint_fast64_t owner;
};

static _Noreturn void nvlink_failure(const char *reason) {
    aether_log_panic(reason, strlen(reason));
}

static NvU64 nvlink_thread(void) {
    NvU64 thread;
    if (os_get_current_thread(&thread) != NV_OK || thread == 0)
        nvlink_failure("nvidia-open: NVLink thread identity unavailable");
    return thread;
}

void *nvlink_malloc(NvLength size) { return umalloc(size); }
void nvlink_free(void *pointer) { ufree(pointer); }
void *nvlink_memset(void *pointer, int value, NvLength size) {
    return memset(pointer, value, size);
}
void *nvlink_memcpy(void *destination, const void *source, NvLength size) {
    return memcpy(destination, source, size);
}
int nvlink_memcmp(const void *left, const void *right, NvLength size) {
    return memcmp(left, right, size);
}

NvU32 nvlink_memRd32(const volatile void *address) {
    aether_io_barrier();
    NvU32 value = *(const volatile NvU32 *)address;
    aether_io_barrier();
    return value;
}

void nvlink_memWr32(volatile void *address, NvU32 value) {
    aether_io_barrier();
    *(volatile NvU32 *)address = value;
    aether_io_barrier();
}

NvU64 nvlink_memRd64(const volatile void *address) {
    aether_io_barrier();
    NvU64 value = *(const volatile NvU64 *)address;
    aether_io_barrier();
    return value;
}

void nvlink_memWr64(volatile void *address, NvU64 value) {
    aether_io_barrier();
    *(volatile NvU64 *)address = value;
    aether_io_barrier();
}

char *nvlink_strcpy(char *destination, const char *source) {
    return memcpy(destination, source, strlen(source) + 1U);
}
NvLength nvlink_strlen(const char *text) { return strlen(text); }
int nvlink_strcmp(const char *left, const char *right) {
    return os_string_compare(left, right);
}

int nvlink_snprintf(char *buffer, NvLength size, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = uvsnprintf(buffer, size, format, arguments);
    va_end(arguments);
    return result;
}

void *nvlink_allocLock(void) {
    struct nvlink_lock *lock = ucalloc(1, sizeof(*lock));
    if (lock != NULL) {
        ulock_init(&lock->lock);
        atomic_init(&lock->owner, 0);
    }
    return lock;
}

void nvlink_acquireLock(void *pointer) {
    struct nvlink_lock *lock = pointer;
    NvU64 thread = nvlink_thread();
    ulock_lock(&lock->lock);
    atomic_store_explicit(&lock->owner, thread, memory_order_release);
}

NvBool nvlink_isLockOwner(void *pointer) {
    struct nvlink_lock *lock = pointer;
    return lock != NULL &&
           atomic_load_explicit(&lock->owner, memory_order_acquire) ==
               nvlink_thread();
}

void nvlink_releaseLock(void *pointer) {
    struct nvlink_lock *lock = pointer;
    if (!nvlink_isLockOwner(lock))
        nvlink_failure("nvidia-open: NVLink lock released by another thread");
    atomic_store_explicit(&lock->owner, 0, memory_order_release);
    ulock_unlock(&lock->lock);
}

void nvlink_freeLock(void *pointer) {
    struct nvlink_lock *lock = pointer;
    if (lock != NULL &&
        atomic_load_explicit(&lock->owner, memory_order_relaxed) != 0)
        nvlink_failure("nvidia-open: freeing an owned NVLink lock");
    ufree(lock);
}

void nvlink_assert(int expression) {
    if (!expression)
        nvlink_failure("nvidia-open: NVLink assertion failed");
}

void nvlink_sleep(unsigned int milliseconds) {
    if (os_delay(milliseconds) != NV_OK)
        nvlink_failure("nvidia-open: NVLink delay failed");
}

NvU64 nvlink_get_platform_time(void) {
    int64_t time = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (time < 0)
        nvlink_failure("nvidia-open: NVLink clock failed");
    return (NvU64)time;
}

int nvlink_is_admin(void) { return os_is_administrator(); }
int nvlink_is_fabric_manager(void *private) {
    (void)private;
    return 0;
}
NvlStatus nvlink_acquire_fabric_mgmt_cap(void *private, NvU64 descriptor) {
    (void)private;
    (void)descriptor;
    return NVL_ERR_NOT_SUPPORTED;
}
