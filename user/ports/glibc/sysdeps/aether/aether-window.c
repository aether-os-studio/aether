/* The table of windows onto memory somebody else has, and the one lock over
   it. See `aether-window.h` for what a window is and why there is a table.

   The table grows with what is put in it: how many windows a program has is
   the program's business, and a compositor with a client per window is not a
   program this could be sized for. It is grown a chunk at a time, each chunk a
   memory object of this library's own, and a record that is given up is kept
   and used again -- so a program that maps and drops the same buffer for ever
   asks for nothing after its first chunk.

   Nothing here calls `malloc`. It cannot: this file is linked into the dynamic
   loader as well as into the library -- `mmap` is one of the loader's calls
   and this is behind `mmap` -- and the loader's own allocation is its own
   business, with `malloc` in it meaning the loader's minimal one. Asking the
   kernel for the chunk is the same call `mmap` itself makes, and it needs no
   part of the C library.

   The lock is taken only when there is something to look for: the count is
   read without it, so a program with no windows at all -- which is every
   program that never mapped a memfd -- pays one load. */

#include <stdbool.h>
#include <stdint.h>

#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/types.h>
#include <unistd.h>

#include "aether-libc.h"
#include "aether-window.h"

/* How many records a chunk holds. Not a limit on windows: a chunk is what the
   table is grown by, and it grows again when one is full. */
#define AETHER_WINDOW_CHUNK 64U

struct window_node {
    struct window_node *next;
    struct aether_window window;
    /* Whether a lookup may use this record: one that has been given up is kept
       for the next window rather than given back. */
    bool used;
};

struct window_chunk {
    struct window_chunk *next;
    struct window_node nodes[AETHER_WINDOW_CHUNK];
};

static struct window_chunk *chunks;
static unsigned int window_count;
static unsigned int window_lock;

/* A handler runs on the frame it interrupted, so one that maps or unmaps --
   and so asks for this lock -- would wait for a frame that cannot run until
   the handler returns. See the gate's declaration for the pair used here. */
static void window_acquire(void) {
    __aether_signal_hold();
    while (__atomic_exchange_n(&window_lock, 1U, __ATOMIC_ACQUIRE) != 0)
        (void)aether_yield();
}

static void window_release(void) {
    /* The lock goes back before the gate is left, because leaving it is where
       a delivery that arrived in the section is made -- and that handler maps
       or unmaps, which asks for this same lock. */
    __atomic_store_n(&window_lock, 0U, __ATOMIC_RELEASE);
    __aether_signal_release();
}

/* A chunk of this library's own: a memory object mapped into the program,
   which is the one kind of memory this file may ask for. Called with the lock
   held, so a second thread cannot grow the table while this does. */
static bool window_grow(void) {
    size_t size = sizeof(struct window_chunk);
    size = (size + AETHER_PAGE_SIZE - 1) & ~(AETHER_PAGE_SIZE - 1);
    int64_t object =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (object < 0)
        return false;
    int64_t placed = aether_map_any(0, (aether_handle_t)object, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    /* What keeps the memory alive is the mapping: the object is not needed
       after it, and this is the only handle to it. */
    (void)aether_destroy_handle((aether_handle_t)object);
    if (placed < 0)
        return false;
    struct window_chunk *chunk = (struct window_chunk *)(uintptr_t)placed;
    chunk->next = chunks;
    for (size_t index = 0; index < AETHER_WINDOW_CHUNK; ++index)
        chunk->nodes[index].used = false;
    chunks = chunk;
    return true;
}

/* The memory a record holds is the object the window is on, and it is given up
   when the window is: the mapping outlives the descriptor that named the
   memfd, and the record is the only other thing that names it. */
static void window_clear(struct aether_window *window) {
    if (window->file_descriptor >= 0)
        (void)close(window->file_descriptor);
    if (window->memory != 0)
        (void)aether_destroy_handle(window->memory);
    *window = (struct aether_window){0};
}

/* Give up every record that overlaps the range. Called with the lock held, by
   a range that has just been unmapped and by one that has just been mapped
   over: a record there describes a mapping that is gone either way, and one
   left behind is what makes a later `mremap` answer with another mapping's
   object. */
static void window_drop(uintptr_t address, size_t length) {
    for (struct window_chunk *chunk = chunks; chunk != NULL;
         chunk = chunk->next)
        for (size_t index = 0; index < AETHER_WINDOW_CHUNK; ++index) {
            struct window_node *node = &chunk->nodes[index];
            if (!node->used)
                continue;
            if (address >= node->window.address + node->window.length ||
                address + length <= node->window.address)
                continue;
            window_clear(&node->window);
            node->used = false;
            __atomic_fetch_sub(&window_count, 1U, __ATOMIC_RELAXED);
        }
}

bool __aether_window_record(uintptr_t address, size_t length,
                            aether_handle_t memory, uint64_t offset,
                            uint32_t protections) {
    if (address == 0 || length == 0 || memory == 0)
        return false;
    int64_t copy = aether_duplicate_handle(
        memory, 0, AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP);
    if (copy < 0)
        return false;
    window_acquire();
    window_drop(address, length);
    struct window_node *node = NULL;
    for (struct window_chunk *chunk = chunks; chunk != NULL && node == NULL;
         chunk = chunk->next)
        for (size_t index = 0; index < AETHER_WINDOW_CHUNK; ++index)
            if (!chunk->nodes[index].used) {
                node = &chunk->nodes[index];
                break;
            }
    if (node == NULL && window_grow())
        node = &chunks->nodes[0];
    bool written = node != NULL;
    if (written) {
        node->used = true;
        node->window = (struct aether_window){
            address, length, (aether_handle_t)copy, offset, protections, -1};
        __atomic_fetch_add(&window_count, 1U, __ATOMIC_RELAXED);
    }
    window_release();
    /* A library that cannot remember a window still maps it: what the record
       is for is growing the window later, and a program that cannot grow one
       is told so by `mremap` rather than given a wrong answer. */
    if (!written)
        (void)aether_destroy_handle((aether_handle_t)copy);
    return written;
}

bool __aether_window_record_file(uintptr_t address, size_t length, int fd,
                                 uint64_t offset) {
    if (address == 0 || length == 0 || fd < 0)
        return false;
    int copy = dup(fd);
    if (copy < 0)
        return false;
    window_acquire();
    window_drop(address, length);
    struct window_node *node = NULL;
    for (struct window_chunk *chunk = chunks; chunk != NULL && node == NULL;
         chunk = chunk->next)
        for (size_t index = 0; index < AETHER_WINDOW_CHUNK; ++index)
            if (!chunk->nodes[index].used) {
                node = &chunk->nodes[index];
                break;
            }
    if (node == NULL && window_grow())
        node = &chunks->nodes[0];
    if (node == NULL) {
        window_release();
        (void)close(copy);
        return false;
    }
    node->used = true;
    node->window = (struct aether_window){address, length, 0, offset, 0, copy};
    __atomic_fetch_add(&window_count, 1U, __ATOMIC_RELAXED);
    window_release();
    return true;
}

void __aether_window_forget(uintptr_t address, size_t length) {
    if (__atomic_load_n(&window_count, __ATOMIC_RELAXED) == 0 || length == 0)
        return;
    window_acquire();
    window_drop(address, length);
    window_release();
}

bool __aether_window_find(uintptr_t address, size_t length,
                          struct aether_window *found) {
    if (__atomic_load_n(&window_count, __ATOMIC_RELAXED) == 0 || length == 0)
        return false;
    bool hit = false;
    window_acquire();
    for (struct window_chunk *chunk = chunks; chunk != NULL && !hit;
         chunk = chunk->next)
        for (size_t index = 0; index < AETHER_WINDOW_CHUNK; ++index) {
            /* From the start of the window and no further than it. A caller
               names the range it believes it has, and what it believes is not
               always what a mapping is: a shared pool is a file's size, and a
               mapping is whole pages of it. So a range the window covers is
               the window. */
            const struct window_node *node = &chunk->nodes[index];
            if (!node->used || node->window.address != address ||
                length > node->window.length)
                continue;
            *found = node->window;
            hit = true;
            break;
        }
    window_release();
    return hit;
}

void __aether_window_move(uintptr_t address, uintptr_t moved,
                          size_t new_length) {
    if (__atomic_load_n(&window_count, __ATOMIC_RELAXED) == 0)
        return;
    window_acquire();
    for (struct window_chunk *chunk = chunks; chunk != NULL;
         chunk = chunk->next)
        for (size_t index = 0; index < AETHER_WINDOW_CHUNK; ++index) {
            /* One window begins where another does not, so the address is the
               whole of what a record is found by. */
            struct window_node *node = &chunk->nodes[index];
            if (!node->used || node->window.address != address)
                continue;
            node->window.address = moved;
            node->window.length = new_length;
            window_release();
            return;
        }
    window_release();
}

void __aether_window_access(uintptr_t address, size_t length,
                            uint32_t protections) {
    if (__atomic_load_n(&window_count, __ATOMIC_RELAXED) == 0 || length == 0)
        return;
    window_acquire();
    for (struct window_chunk *chunk = chunks; chunk != NULL;
         chunk = chunk->next)
        for (size_t index = 0; index < AETHER_WINDOW_CHUNK; ++index) {
            struct window_node *node = &chunk->nodes[index];
            if (!node->used ||
                address >= node->window.address + node->window.length ||
                address + length <= node->window.address)
                continue;
            node->window.protections = protections;
        }
    window_release();
}
