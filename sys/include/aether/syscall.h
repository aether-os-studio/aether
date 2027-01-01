#ifndef AETHER_SYSCALL_H
#define AETHER_SYSCALL_H

/* Native ABI: each functional group reserves 16 syscall numbers. */

/* System: 0x00-0x0f. */
#define AETHER_SYS_CLOCK 0x00
#define AETHER_SYS_GET_KERNEL_INFO 0x01
#define AETHER_SYS_LOG_PRINT 0x02
#define AETHER_SYS_LOG_PANIC 0x03
#define AETHER_SYS_SYSTEM_SHUTDOWN 0x04

/* Native syscall numbers use bit 30 as a tag, with bits 0–29 for the number. */
#define AETHER_NATIVE_SYSCALL_TAG 0x40000000

/* Handle spaces and capabilities: 0x10-0x1f. */
#define AETHER_SYS_HANDLE_SPACE_CREATE 0x10
#define AETHER_SYS_DESTROY_HANDLE 0x11
#define AETHER_SYS_DUPLICATE_HANDLE 0x12

/* Address spaces and memory: 0x20-0x2f. */
#define AETHER_SYS_ADDRESS_SPACE_CREATE 0x20
#define AETHER_SYS_MEMORY_CREATE 0x21
#define AETHER_SYS_MEMORY_SEAL 0x22
#define AETHER_SYS_MEMORY_RESIZE 0x23
#define AETHER_SYS_MEMORY_COPY 0x24
#define AETHER_SYS_MEMORY_PAGER 0x25
#define AETHER_SYS_MEMORY_READY 0x26
#define AETHER_SYS_MAP 0x27
#define AETHER_SYS_UNMAP 0x28
#define AETHER_SYS_PROTECT 0x29
#define AETHER_SYS_REMAP 0x2a
#define AETHER_SYS_MINCORE 0x2b
#define AETHER_SYS_SYNC_CODE 0x2c
#define AETHER_SYS_MEMORY_VIEW 0x2d
#define AETHER_SYS_MEMORY_READ 0x2e
#define AETHER_SYS_MEMORY_WRITE 0x2f

/* Threads and scheduling: 0x30-0x3f. */
#define AETHER_SYS_THREAD_CREATE 0x30
#define AETHER_SYS_THREAD_CLONE 0x31
#define AETHER_SYS_THREAD_EXIT 0x32
#define AETHER_SYS_STOP_THREAD 0x33
#define AETHER_SYS_BLOCK_THREAD 0x34
#define AETHER_SYS_UNBLOCK_THREAD 0x35
#define AETHER_SYS_THREAD_INFO 0x36
#define AETHER_SYS_GET_REGISTERS 0x37
#define AETHER_SYS_SET_REGISTERS 0x38
#define AETHER_SYS_THREAD_SET_TLS 0x39
#define AETHER_SYS_INTERRUPT_CONFIGURE 0x3a
#define AETHER_SYS_THREAD_INTERRUPT 0x3b
#define AETHER_SYS_CONTEXT_RESTORE 0x3c
#define AETHER_SYS_YIELD 0x3d
#define AETHER_SYS_THREAD_POINTER 0x3e
#define AETHER_SYS_FAULT_CONFIGURE 0x3f
#define AETHER_SYS_THREAD_SCHEDULER 0x47
#define AETHER_SYS_THREAD_SCHEDULER_INFO 0x48

/* Current-thread pointer registers. AUX is the user GS base on x86_64. */
#define AETHER_THREAD_READ_TLS 0U
#define AETHER_THREAD_WRITE_TLS 1U
#define AETHER_THREAD_READ_AUX 2U
#define AETHER_THREAD_WRITE_AUX 3U

/* Programs: 0x40-0x4f. */
#define AETHER_SYS_PROGRAM_EXIT 0x40
#define AETHER_SYS_STOP_PROGRAM 0x41
#define AETHER_SYS_PAUSE_PROGRAM 0x42
#define AETHER_SYS_RESUME_PROGRAM 0x43
#define AETHER_SYS_PROGRAM_THREAD 0x44
#define AETHER_SYS_PROGRAM_INFO 0x45
#define AETHER_SYS_PROGRAM_THREAD_AT 0x46
#define AETHER_SYS_PROGRAM_REPLACE 0x49
#define AETHER_SYS_WAIT_PROGRAMS 0x4a
#define AETHER_SYS_WAIT_THREAD 0x4b
#define AETHER_SYS_PROGRAM_NEXT 0x4c
#define AETHER_SYS_PROGRAM_CONTROL 0x4d

/* IPC queues and channels: 0x50-0x5f. */
#define AETHER_SYS_QUEUE_CREATE 0x50
#define AETHER_SYS_QUEUE_MAP 0x51
#define AETHER_SYS_CHANNEL_CREATE 0x52
#define AETHER_SYS_CHANNEL_STATUS 0x53
#define AETHER_SYS_CHANNEL_CLOSE 0x54
#define AETHER_SYS_CHANNEL_SEND 0x55
#define AETHER_SYS_CHANNEL_SEND_INLINE 0x56
#define AETHER_SYS_QUEUE_CLAIM 0x59
#define AETHER_SYS_QUEUE_WATCH 0x5a
#define AETHER_SYS_QUEUE_UNWATCH 0x5b
#define AETHER_SYS_WAIT_QUEUE 0x5c
#define AETHER_SYS_WAIT_SOURCES 0x5d
#define AETHER_SYS_CHANNEL_MAP 0x5e
#define AETHER_SYS_CHANNEL_NOTIFY 0x5f

/* Futex synchronization: 0x60-0x6f. */
#define AETHER_SYS_FUTEX_WAIT 0x60
#define AETHER_SYS_FUTEX_WAKE 0x61
#define AETHER_SYS_FUTEX_GUARD 0x63

/* Devices and DMA: 0x70-0x7f. */
#define AETHER_SYS_DEVICE_OPEN 0x70
#define AETHER_SYS_DEVICE_ACCESS 0x71
#define AETHER_SYS_DMA_CREATE 0x72
#define AETHER_SYS_DMA_INFO 0x73
#define AETHER_SYS_DMA_RUN 0x74
#define AETHER_SYS_DMA_SYNC 0x75
#define AETHER_SYS_DEVICE_CONFIG 0x76
#define AETHER_SYS_DEVICE_PCI_CONFIG 0x77
#define AETHER_SYS_DEVICE_SLICE 0x78
#define AETHER_SYS_DEVICE_GATHER 0x79
#define AETHER_SYS_MEMORY_BUSY 0x7a
#define AETHER_SYS_MEMORY_SAME 0x7b
#define AETHER_SYS_DISCARD 0x7c
#define AETHER_SYS_DEVICE_IRQ 0x7d
#define AETHER_SYS_DEVICE_CONSOLE_CLAIM 0x7e

/* Inline messages carry no capability. Send: channel, cookie, length, words[3].
 * Call: channel, queue, deadline, cookie, length, word. */

#ifndef __ASSEMBLER__
#include <aether/thread.h>
#include <aether/info.h>
#include <stddef.h>

enum aether_clock {
    AETHER_CLOCK_MONOTONIC,
    AETHER_CLOCK_RTC,
    AETHER_CLOCK_REALTIME,
};
struct aether_futex_wait {
    uint64_t address;
    uint32_t expected;
    uint32_t reserved;
};
enum aether_log_level {
    AETHER_LOG_TRACE,
    AETHER_LOG_DEBUG,
    AETHER_LOG_INFO,
    AETHER_LOG_WARN,
    AETHER_LOG_ERROR
};

#define AETHER_LOG_RECORD_ONLY 1U
#define AETHER_LOG_STREAM 2U
#define AETHER_LOG_LIMIT 1024U

#define AETHER_MAP_OPTIONS_VERSION 1U
#define AETHER_MEMORY_SHARED (1U << 0)
/* Place the mapping at exactly `hint`, or fail. */
#define AETHER_MAP_FIXED (1U << 0)
/* Allocate private zero-filled memory; memory and offset must be zero.
 * Mapping protections may include both write and execute for JIT runtimes.
 * Permission changes preserve private backing and fork isolation; they do not
 * unseal transferable memory objects. */
#define AETHER_MAP_ANONYMOUS (1U << 1)
/* Private pages can be writable with a read-only backing handle. Writes
 * affect only private pages. */
#define AETHER_MAP_PRIVATE (1U << 2)
/* With FIXED, replace any mappings in the range without exposing a free hole
 * to concurrent address allocation. Without this flag FIXED rejects overlap. */
#define AETHER_MAP_REPLACE (1U << 3)
/* Retain the memory object across clones; excludes PRIVATE and ANONYMOUS. */
#define AETHER_MAP_SHARED (1U << 4)

/* The argument structure both mapping calls are built from. */
struct aether_map_options {
    uint32_t version;
    uint32_t flags;
    /* Zero maps into the calling program's own address space. */
    aether_handle_t address_space;
    aether_handle_t memory;
    /* Zero means the kernel chooses the address. */
    uint64_t hint;
    uint64_t offset;
    uint64_t length;
    uint32_t protections;
    uint32_t reserved;
};

int64_t aether_call6(uint64_t number, uint64_t arg0, uint64_t arg1,
                     uint64_t arg2, uint64_t arg3, uint64_t arg4,
                     uint64_t arg5);
/* Private zero-filled view of immutable bytes, sharing complete source pages.
 * Bytes outside [prefix, prefix + file_size) are zero, including page tails. */
int64_t aether_memory_view(aether_handle_t source, size_t source_offset,
                           size_t file_size, size_t total, size_t prefix,
                           uint32_t protections);
int64_t aether_clock(enum aether_clock clock);
int64_t aether_handle_space_create(void);
int64_t aether_address_space_create(void);
int64_t aether_memory_create(size_t size, uint32_t protections);
int64_t aether_memory_create_shared(size_t size, uint32_t protections);
/* Whether another handle, mapping or in-flight operation retains the memory. */
int aether_memory_busy(aether_handle_t memory);
int aether_memory_same(aether_handle_t first, aether_handle_t second);
/* Make a memory object larger, in place. A size no larger than the one it has
 * is not an error and does nothing: this only ever adds. */
int aether_memory_resize(aether_handle_t memory, size_t size);
int aether_memory_copy(aether_handle_t source, uint64_t source_offset,
                       aether_handle_t destination, uint64_t destination_offset,
                       size_t length);
int aether_memory_read(aether_handle_t memory, uint64_t offset,
                       void *destination, size_t length);
int aether_memory_write(aether_handle_t memory, uint64_t offset,
                        const void *source, size_t length);
/* Hand a memory object's pages to a pager, and stop being the one that makes
 * them: a fault on a page the pager has not supplied goes out on `channel` as a
 * demand -- `cookie`, the page index -- that the pager answers by copying the
 * page in. */
int aether_memory_pager(aether_handle_t memory, aether_handle_t channel,
                        uint64_t cookie);
/* Say that `count` pages from `index` have arrived, for a pager with nothing to
 * copy because the file ended first: the pages are what a hole reads as, and
 * the faults asleep on them are woken. */
int aether_memory_ready(aether_handle_t memory, uint64_t index, uint64_t count);
/* Atomically adopt inactive spaces and a new entry context. The caller
 * must be its program's sole thread. The existing program and thread
 * identities, scheduling policy and externally held handles survive. */
int aether_program_replace(const struct aether_thread_options *options);
int64_t aether_thread_create(const struct aether_thread_options *options);
int aether_thread_clone(aether_handle_t source,
                        struct aether_thread_clone_result *result);
int aether_stop_thread(aether_handle_t thread, int64_t code);
int aether_stop_program(aether_handle_t anchor, int64_t code);
int aether_pause_program(aether_handle_t anchor);
int aether_resume_program(aether_handle_t anchor);
int64_t aether_program_thread(aether_handle_t anchor, uint64_t identifier);
int64_t aether_program_thread_at(aether_handle_t anchor, uint64_t index);
/* Wait for an anchored program to exit or for a futex notification. As for
 * queue waits, AETHER_BUSY means a word changed before the wait was armed. */
int aether_wait_programs(const aether_handle_t *anchors, size_t count,
                         const struct aether_futex_wait *words, size_t n_words,
                         uint64_t deadline);
int aether_program_next(uint64_t after, struct aether_program_sample *sample);
int aether_program_control(uint64_t id, uint32_t action, int64_t code);
int aether_program_info(aether_handle_t anchor,
                        struct aether_program_info *info);
uint64_t aether_thread_entry_stack(uint64_t top);
int aether_thread_redirect(aether_handle_t thread, uint64_t entry,
                           uint64_t stack, uint64_t argument);
int aether_destroy_handle(aether_handle_t handle);
int64_t aether_duplicate_handle(aether_handle_t handle,
                                aether_handle_t destination, uint32_t rights);
/* Both return the address the mapping landed on, or a negative error. */
int64_t aether_map(const struct aether_map_options *options);
int64_t aether_map_any(aether_handle_t space, aether_handle_t memory,
                       size_t offset, size_t length, uint32_t protections);
int aether_map_fixed(aether_handle_t space, uint64_t address,
                     aether_handle_t memory, size_t offset, size_t length,
                     uint32_t protections);
int aether_unmap(aether_handle_t space, uint64_t address, size_t length);
int aether_remap(aether_handle_t space, uint64_t address,
                 aether_handle_t memory, size_t offset, size_t length,
                 uint32_t protections);
int aether_protect(aether_handle_t space, uint64_t address, size_t length,
                   uint32_t protections);
/* Which pages of a range are mapped, one byte each in `vector`, which is the
 * caller's and is as long as the range is pages. */
int aether_mincore(aether_handle_t space, uint64_t address, size_t length,
                   unsigned char *vector);
int aether_discard(aether_handle_t space, uint64_t address, size_t length);
int aether_get_registers(aether_handle_t thread,
                         struct aether_registers *registers);
int aether_set_registers(aether_handle_t thread,
                         const struct aether_registers *registers);
int aether_block_thread(aether_handle_t thread);
int aether_unblock_thread(aether_handle_t thread);
AETHER_NORETURN void aether_thread_exit(int64_t code);
AETHER_NORETURN void aether_program_exit(int64_t code);
int aether_yield(void);
int aether_thread_info(aether_handle_t thread, struct aether_thread_info *info);
/* Wait for a thread to exit or the absolute monotonic deadline to arrive.
 * AETHER_OK means either occurred. Use UINT64_MAX for an indefinite wait. */
int aether_wait_thread(aether_handle_t thread, uint64_t deadline);
int aether_thread_set_tls(uint64_t pointer);
int64_t aether_thread_pointer(uint32_t operation, uint64_t pointer);
int aether_sync_code(void);
int aether_log_print(enum aether_log_level level, const char *message,
                     size_t length);
int aether_log_record(const char *message, size_t length);
int aether_log_stream(enum aether_log_level level, const char *message,
                      size_t length);
AETHER_NORETURN void aether_log_panic(const char *message, size_t length);
int aether_memory_seal(aether_handle_t memory);
int aether_futex_wait(const uint32_t *word, uint32_t expected,
                      uint64_t deadline);
/* When the last copy of this capability closes, publish 1 to an aligned
 * word in writable shared memory and wake its waiters. Unmapping the word
 * does not cancel the notification. */
int64_t aether_futex_guard(uint32_t *word);
int64_t aether_futex_wake(const uint32_t *word, uint32_t count);
int aether_futex_wait_many(const struct aether_futex_wait *words, size_t count,
                           uint64_t deadline);
/* Powers the machine off. */
AETHER_NORETURN void aether_system_shutdown(void);
#endif
#endif
