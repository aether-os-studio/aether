#include "host-sync.h"
#include "host-thread.h"
#include <aether/format.h>
#include <aether/ipc.h>
#include <aether/lock.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>
#include <stdatomic.h>

#ifdef LCOMPAT_HOST_MMU_EXTENSIONS
void *lkl_ioremap(lkl_long_t address, lkl_ulong_t size);
#else
void *lkl_ioremap(lkl_long_t address, int size);
#endif
int lkl_iomem_access(const volatile void *address, void *val, int size,
                     int write);
void lcompat_jump_set(struct lkl_jmp_buf *buf, void (*fn)(void));
void lcompat_jump_back(struct lkl_jmp_buf *buf, int value);

struct host_timer {
    void (*fire)(void);
    struct ulock lock;
    uint64_t deadline;
    atomic_uint changed;
    bool stopped;
};

static void timer_worker(void *arg) {
    struct host_timer *timer = arg;
    aether_lkl_thread_detach();
    ulock_lock(&timer->lock);
    while (!timer->stopped) {
        uint64_t deadline = timer->deadline;
        unsigned int seq = atomic_load(&timer->changed);
        if (deadline && aether_lkl_time() >= deadline) {
            timer->deadline = 0;
            ulock_unlock(&timer->lock);
            timer->fire();
        } else {
            ulock_unlock(&timer->lock);
            (void)aether_futex_wait((const uint32_t *)&timer->changed, seq,
                                    deadline ? deadline : AETHER_WAIT_FOREVER);
        }
        ulock_lock(&timer->lock);
    }
    ulock_unlock(&timer->lock);
    ufree(timer);
}

static void *timer_alloc(void (*fire)(void)) {
    struct host_timer *timer = ucalloc(1, sizeof(*timer));
    if (timer) {
        timer->fire = fire;
        if (!aether_lkl_thread_create(timer_worker, timer)) {
            ufree(timer);
            return NULL;
        }
    }
    return timer;
}

static int timer_set(void *arg, lkl_ulong_t delta) {
    struct host_timer *timer = arg;
    ulock_lock(&timer->lock);
    uint64_t now = aether_lkl_time();
    timer->deadline = delta > UINT64_MAX - now ? UINT64_MAX
                      : delta                  ? now + delta
                                               : 0;
    atomic_fetch_add(&timer->changed, 1);
    (void)aether_futex_wake((const uint32_t *)&timer->changed, 1);
    ulock_unlock(&timer->lock);
    return 0;
}

static void timer_free(void *arg) {
    /* Can be called from the callback itself with the LKL CPU held. */
    struct host_timer *timer = arg;
    ulock_lock(&timer->lock);
    timer->stopped = true;
    atomic_fetch_add(&timer->changed, 1);
    (void)aether_futex_wake((const uint32_t *)&timer->changed, 1);
    ulock_unlock(&timer->lock);
}

static void *host_alloc(lkl_ulong_t size) { return umalloc(size); }
static void *host_memcpy(void *dst, const void *src, lkl_ulong_t size) {
    return memcpy(dst, src, size);
}
static void *host_memmove(void *dst, const void *src, lkl_ulong_t size) {
    return memmove(dst, src, size);
}
static void *host_memset(void *dst, int byte, lkl_ulong_t size) {
    return memset(dst, byte, size);
}

/* MMU-enabled guests need several virtual mappings of the same RAM.
 * The PCI adapter replaces these callbacks with its DMA-backed page arena. */
static struct {
    aether_handle_t memory;
    uintptr_t base, vmalloc;
    size_t size, vmalloc_size;
} arena;

static void arena_init(lkl_ulong_t size) {
    int64_t result = aether_memory_create(
        size, AETHER_PROT_READ | AETHER_PROT_WRITE | AETHER_PROT_EXECUTE);
    if (result > 0) {
        arena.memory = (aether_handle_t)result;
        arena.size = size;
    }
}

static bool in_vmalloc(uintptr_t address, size_t size) {
    return arena.vmalloc && address >= arena.vmalloc &&
           size <= arena.vmalloc_size &&
           address - arena.vmalloc <= arena.vmalloc_size - size;
}

#ifdef LCOMPAT_HOST_MMU_EXTENSIONS
static lkl_ulong_t arena_reserve(lkl_ulong_t hint, lkl_ulong_t size) {
    int64_t result = aether_map(
        &(struct aether_map_options){.version = AETHER_MAP_OPTIONS_VERSION,
                                     .flags = AETHER_MAP_ANONYMOUS,
                                     .hint = hint,
                                     .length = size});
    if (result < 0)
        return 0;
    arena.vmalloc = (uintptr_t)result;
    arena.vmalloc_size = size;
    return arena.vmalloc;
}
#endif

static void *arena_map(void *address, lkl_ulong_t offset, lkl_ulong_t size,
                       enum lkl_prot prot) {
    if (!arena.memory || offset > arena.size || size > arena.size - offset)
        return NULL;
    int64_t result = aether_map(&(struct aether_map_options){
        .version = AETHER_MAP_OPTIONS_VERSION,
        .flags =
            AETHER_MAP_FIXED |
            (in_vmalloc((uintptr_t)address, size) ? AETHER_MAP_REPLACE : 0),
        .hint = (uintptr_t)address,
        .length = size,
        .memory = arena.memory,
        .offset = offset,
        .protections = aether_lkl_protections(prot)});
    if (result < 0)
        return NULL;
    if (!arena.base)
        arena.base = (uintptr_t)result;
    return (void *)(uintptr_t)result;
}

static int arena_unmap(void *address, lkl_ulong_t size) {
    if (in_vmalloc((uintptr_t)address, size))
        return aether_map(&(struct aether_map_options){
                   .version = AETHER_MAP_OPTIONS_VERSION,
                   .flags = AETHER_MAP_ANONYMOUS | AETHER_MAP_FIXED |
                            AETHER_MAP_REPLACE,
                   .hint = (uintptr_t)address,
                   .length = size}) < 0
                   ? -1
                   : 0;
    return aether_lkl_munmap(address, size);
}

static void host_page_free(void *address, lkl_ulong_t size) {
    aether_lkl_page_free(address, size);
    if (arena.base && (uintptr_t)address == arena.base && size == arena.size) {
        if (arena.vmalloc)
            (void)aether_unmap(0, arena.vmalloc, arena.vmalloc_size);
        (void)aether_destroy_handle(arena.memory);
        arena.memory = 0;
        arena.base = arena.vmalloc = 0;
        arena.size = arena.vmalloc_size = 0;
    }
}

struct lkl_host_operations lkl_host_ops = {
    .print = aether_lkl_print,
    .panic = aether_lkl_panic,
    .sem_alloc = aether_lkl_sem_alloc,
    .sem_free = aether_lkl_sem_free,
    .sem_up = aether_lkl_sem_up,
    .sem_down = aether_lkl_sem_down,
    .mutex_alloc = aether_lkl_mutex_alloc,
    .mutex_free = aether_lkl_mutex_free,
    .mutex_lock = aether_lkl_mutex_lock,
    .mutex_unlock = aether_lkl_mutex_unlock,
    .thread_create = aether_lkl_thread_create,
    .thread_detach = aether_lkl_thread_detach,
    .thread_self = aether_lkl_thread_self,
    .thread_equal = aether_lkl_thread_equal,
    .thread_join = aether_lkl_thread_join,
    .thread_exit = aether_lkl_thread_exit,
    .thread_stack = aether_lkl_thread_stack,
    .tls_alloc = aether_lkl_tls_alloc,
    .tls_free = aether_lkl_tls_free,
    .tls_set = aether_lkl_tls_set,
    .tls_get = aether_lkl_tls_get,
    .time = aether_lkl_time,
    .timer_alloc = timer_alloc,
    .timer_free = timer_free,
    .timer_set_oneshot = timer_set,
    .mem_alloc = host_alloc,
    .mem_free = ufree,
    .page_alloc = aether_lkl_page_alloc,
    .page_free = host_page_free,
    .mmap = aether_lkl_mmap,
    .munmap = arena_unmap,
    .shmem_init = arena_init,
#ifdef LCOMPAT_HOST_MMU_EXTENSIONS
    .reserve_vmalloc = arena_reserve,
#endif
    .shmem_mmap = arena_map,
    .memcpy = host_memcpy,
    .memmove = host_memmove,
    .memset = host_memset,
    .ioremap = lkl_ioremap,
    .iomem_access = lkl_iomem_access,
    .jmp_buf_set = lcompat_jump_set,
    .jmp_buf_longjmp = lcompat_jump_back};

static int host_vprint(const char *format, va_list args) {
    va_list copy;
    va_copy(copy, args);
    char local[256];
    int length = uvsnprintf(local, sizeof(local), format, copy);
    va_end(copy);
    if (length < 0 || !lkl_host_ops.print)
        return length;
    if ((size_t)length < sizeof(local)) {
        lkl_host_ops.print(local, length);
    } else {
        char *buf = umalloc((size_t)length + 1);
        if (!buf)
            return -1;
        uvsnprintf(buf, (size_t)length + 1, format, args);
        lkl_host_ops.print(buf, length);
        ufree(buf);
    }
    return length;
}

int lkl_printf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int length = host_vprint(format, args);
    va_end(args);
    return length;
}

void lkl_bug(const char *format, ...) {
    va_list args;
    va_start(args, format);
    (void)host_vprint(format, args);
    va_end(args);
    aether_lkl_panic();
}
