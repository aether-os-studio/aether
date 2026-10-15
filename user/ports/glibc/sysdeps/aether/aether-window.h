/* The windows this library has on memory somebody else also has.

   A memfd mapped shared is such a window: the pages are the file's, so a
   second mapping of the same object at the same offset is the same bytes and
   needs no copy. That is what makes such a mapping the one kind that can be
   grown -- and `mremap` is how a shared-memory pool grows, which is how every
   Wayland client's buffer is made and how the compositor's own view of it
   grows as the client draws more.

   The address alone does not say any of what a grow needs: which object, where
   in it, and what the window may be used for. So the window is written down
   when it is made, and `mremap` reads it back. A mapping of anything else is
   not written down and a `mremap` of one is refused, which is the answer this
   system gave for every mapping before there was a table at all. */

#ifndef AETHER_WINDOW_H
#define AETHER_WINDOW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <aether/types.h>

struct aether_window {
    uintptr_t address;
    size_t length;
    /* The object itself, held by this record and given up when the record is:
       the mapping outlives the descriptor that named the memfd, and this is
       the only other thing that names the memory. */
    aether_handle_t memory;
    uint64_t offset;
    uint32_t protections;
    /* A duplicated descriptor for a writable shared file mapping, or -1. */
    int file_descriptor;
};

/* Write a window down. False if the table is full or the lengths are not
   sizes a mapping can have; the handle is copied, so the caller's is still
   its own. */
bool __aether_window_record(uintptr_t address, size_t length,
                            aether_handle_t memory, uint64_t offset,
                            uint32_t protections) attribute_hidden;
bool __aether_window_record_file(uintptr_t address, size_t length, int fd,
                                 uint64_t offset) attribute_hidden;

/* Take back every window in the range. */
void __aether_window_forget(uintptr_t address, size_t length) attribute_hidden;

/* What was written down for the range, if anything was. */
bool __aether_window_find(uintptr_t address, size_t length,
                          struct aether_window *found) attribute_hidden;

/* The window is somewhere else now, or is a different length, or both. */
void __aether_window_move(uintptr_t address, uintptr_t moved,
                          size_t new_length) attribute_hidden;

/* The window may be used for something else now, which is a `mprotect` and
   changes what a later grow of it will ask for. */
void __aether_window_access(uintptr_t address, size_t length,
                            uint32_t protections) attribute_hidden;

#endif
