/* Map memory-backed files directly and use the POSIX pager for disk files. */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include <aether/posix.h>
#include <aether/syscall.h>

#include "aether-cdev.h"
#include "aether-card.h"
#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-window.h"

/* A mapping of a plain file that a copy can answer: either not shared, or
   shared and not writable. Asked where the flags are judged, so that the
   refusal a caller gets names the thing that cannot be done rather than the
   flag it used to ask. */
static int copyable(int flags, int prot) {
    if ((flags & MAP_SHARED) == 0)
        return 1;
    return (prot & PROT_WRITE) == 0;
}

/* The access a caller asked for, as the kernel names it. `PROT_NONE` is the
   empty set and is still a mapping: it is how a reservation is made, and
   `_dl_map_object_from_fd` makes one before laying segments over it. */
static uint32_t access_of(int prot) {
    if (prot == PROT_NONE)
        return 0;
    return AETHER_PROT_READ |
           ((prot & PROT_WRITE) != 0 ? AETHER_PROT_WRITE : 0) |
           ((prot & PROT_EXEC) != 0 ? AETHER_PROT_EXECUTE : 0);
}

/* `__aether_finish` answers an `int`, and this call's failure is the one
   pointer that is not an address. The standard spells it `MAP_FAILED`, and a
   caller compares against that and not against null. */
static void *failed(int error) {
    (void)__aether_finish(error);
    return MAP_FAILED;
}

/* The flags with an answer behind them. The four that are not `MAP_FIXED` and
   are not `MAP_PRIVATE` are hints about how the pages will be used and say
   nothing about where they come from, so they are taken and not acted on. */
static int flags_understood(int flags) {
    const int understood = MAP_PRIVATE | MAP_SHARED | MAP_FIXED |
                           MAP_FIXED_NOREPLACE | MAP_ANONYMOUS | MAP_NORESERVE |
                           MAP_STACK | MAP_POPULATE | MAP_DENYWRITE |
                           MAP_EXECUTABLE;
    if ((flags & ~understood) != 0)
        return 0;
    /* One of the two, and not both: glibc's own header calls the pair
       mutually exclusive and a call that set neither has not said what it
       wants done with the changes. Which one it is decides what can answer
       it, and that is not this question -- see `copyable`. */
    const int pair = flags & (MAP_PRIVATE | MAP_SHARED);
    return pair == MAP_PRIVATE || pair == MAP_SHARED;
}

static uint32_t map_placement(int flags) {
    if ((flags & MAP_FIXED_NOREPLACE) != 0)
        return AETHER_MAP_FIXED;
    if ((flags & MAP_FIXED) != 0)
        return AETHER_MAP_FIXED | AETHER_MAP_REPLACE;
    return 0;
}

static int64_t map_memory(void *addr, aether_handle_t memory, size_t offset,
                          size_t length, uint32_t protections, uint32_t flags) {
    const struct aether_map_options options = {.version =
                                                   AETHER_MAP_OPTIONS_VERSION,
                                               .flags = flags,
                                               .memory = memory,
                                               .hint = (uintptr_t)addr,
                                               .offset = offset,
                                               .length = length,
                                               .protections = protections};
    int64_t result = aether_map(&options);
    if (result >= 0 && (flags & AETHER_MAP_REPLACE) != 0)
        __aether_window_forget((uintptr_t)addr, length);
    return result;
}

/* A shared mapping of a memfd or tmpfs file, or `ENOSYS` for another file --
   which is the answer for every ordinary file, and leaves the call to the copy
   below.

   A memfd is memory with a descriptor in front of it, and the server hands
   over the memory object that descriptor names. So the mapping is a window on
   the very pages the other programs that map the same memfd are looking at,
   which is the whole of what a shared buffer is and the one thing a copy
   cannot be. Nothing is read into the object and nothing is recorded to write
   back: this mapping *is* the file, and the bytes a program writes through it
   are already the memfd's. */
static int shared_memory(int fd, void *addr, size_t len, int prot, int flags,
                         off_t offset, void **window) {
    if (!flags_understood(flags) ||
        (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0)
        return EINVAL;
    if ((offset & (off_t)(AETHER_PAGE_SIZE - 1)) != 0)
        return EINVAL;
    aether_handle_t memory = 0;
    uint64_t used = 0;
    uint64_t capacity = 0;
    uint32_t maximum_access = 0;
    int error = __aether_file_memory(fd, (prot & PROT_WRITE) != 0, &memory,
                                     &used, &capacity, &maximum_access);
    if (error != 0)
        /* Filesystem regular files are handled by the pager below. */
        return error;
    /* Memory that cannot run code is left to the copy below; a memfd's own
       memory is mapped as itself, so a JIT's writable view is what runs. */
    if ((prot & PROT_EXEC) != 0 &&
        (maximum_access & AETHER_PROT_EXECUTE) == 0) {
        (void)aether_destroy_handle(memory);
        return ENOTSUP;
    }
    if (len > SIZE_MAX - (AETHER_PAGE_SIZE - 1)) {
        (void)aether_destroy_handle(memory);
        return ENOMEM;
    }
    const size_t length =
        (len + AETHER_PAGE_SIZE - 1) & ~(AETHER_PAGE_SIZE - 1);
    /* What there is to map: the file's length rounded up to whole pages, and
       no more than the object has room for. */
    uint64_t end =
        (used + AETHER_PAGE_SIZE - 1) & ~(uint64_t)(AETHER_PAGE_SIZE - 1);
    if (end > capacity)
        end = capacity;
    if ((uint64_t)offset >= end || (uint64_t)length > end - (uint64_t)offset) {
        (void)aether_destroy_handle(memory);
        return ENOTSUP;
    }
    /* Start with the access the descriptor permits, then apply the requested
       protections. A read-only descriptor never gets a writable capability. */
    const uint32_t writable = maximum_access;
    int64_t placed = map_memory(addr, memory, (size_t)offset, length, writable,
                                map_placement(flags) | AETHER_MAP_SHARED);
    /* What keeps the mapping alive is the mapping: the object is not needed
       after it, and this is the only handle to it. */
    if (placed < 0) {
        (void)aether_destroy_handle(memory);
        return __aether_errno((int)placed);
    }
    const uint32_t access = access_of(prot);
    if (access != writable) {
        int result = aether_protect(0, (uint64_t)placed, length, access);
        if (result != AETHER_OK) {
            (void)aether_unmap(0, (uint64_t)placed, length);
            (void)aether_destroy_handle(memory);
            return __aether_errno(result);
        }
    }
    /* And what a later grow of this window needs is written down while the
       handle is still this call's: see `aether-window.h`. */
    (void)__aether_window_record((uintptr_t)placed, length, memory,
                                 (uint64_t)offset, access);
    (void)aether_destroy_handle(memory);
    *window = (void *)(uintptr_t)placed;
    return 0;
}

/* The file's bytes, from `offset` for `length`, into a window onto `memory`.
   Reading past the end is not an error and does not fill the rest: an object's
   pages are made when they are written and are zero until then, which is what
   a reader past the end of a file is owed. */
static int fill_from_file(aether_handle_t memory, size_t length, int fd,
                          off_t offset, int64_t window) {
    size_t filled = 0;
    while (filled < length) {
        ssize_t got =
            __pread64(fd, (char *)(uintptr_t)window + filled, length - filled,
                      (off64_t)offset + (off64_t)filled);
        if (got < 0)
            return errno;
        if (got == 0)
            break;
        filled += (size_t)got;
    }
    return 0;
}

void *__mmap(void *addr, size_t len, int prot, int flags, int fd,
             off_t offset) {
    if (len == 0)
        return failed(EINVAL);
    uint32_t placement = map_placement(flags);

    /* A card's buffer is already mapped, so the window is the address the
       offset names. Asked before the flags are judged: a card is a mapping
       whose memory is the device's, whatever the flags say. */
    if ((flags & MAP_ANONYMOUS) == 0 && fd >= 0) {
        void *pixels = NULL;
        int card = 0;
        if (__aether_cdev_map(fd, addr, len, prot, flags, (uint64_t)offset,
                              &pixels, &card))
            return card == 0 ? pixels : failed(card);
        if (__aether_card_map(fd, (uint64_t)offset, len, &pixels, &card))
            return card == 0 ? pixels : failed(card);
    }

    if (addr != NULL && ((uintptr_t)addr & (AETHER_PAGE_SIZE - 1)) != 0)
        return failed(EINVAL);
    if (placement != 0 && addr == NULL)
        return failed(EINVAL);

    /* Memfds and tmpfs regular files already have a shared backing object.
       Map that object directly; other files use the file mapping path below. */
    if ((flags & MAP_ANONYMOUS) == 0 && (flags & MAP_SHARED) != 0 && fd >= 0) {
        void *shared = NULL;
        int error = shared_memory(fd, addr, len, prot, flags, offset, &shared);
        if (error == 0)
            return shared;
        /* A regular filesystem file has no direct memory object. Let the
           pager-backed MAP_SHARED path below answer it; only fixed argument
           errors are final here. */
        if (error != ENOSYS && error != EOPNOTSUPP)
            return failed(error);
    }

    if ((prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0)
        return failed(EINVAL);
    /* Private anonymous JIT memory has no transferable object capability. */
    if ((prot & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC) &&
        (flags & (MAP_ANONYMOUS | MAP_PRIVATE)) !=
            (MAP_ANONYMOUS | MAP_PRIVATE))
        return failed(ENOTSUP);
    if (!flags_understood(flags))
        return failed((flags & MAP_SHARED) != 0 ? ENOSYS : EINVAL);
    const int anonymous = (flags & MAP_ANONYMOUS) != 0;
    if (!anonymous) {
        if (fd < 0)
            return failed(EBADF);
        /* An offset that is not on a page boundary names a page and a place
           inside it, and a mapping has no place inside a page. Linux refuses
           it and so does this. */
        if (offset < 0 || (offset & (off_t)(AETHER_PAGE_SIZE - 1)) != 0)
            return failed(EINVAL);
    }

    /* A mapping is whole pages, so the object is the length rounded up; the
       caller was promised `len` bytes and gets at least that. */
    if (len > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
        return failed(ENOMEM);
    size_t length = (len + AETHER_PAGE_SIZE - 1) & ~(AETHER_PAGE_SIZE - 1);

    /* Private anonymous mappings retain their backing across JIT permission
       changes, including simultaneous write and execute access. */
    if (anonymous && (flags & MAP_PRIVATE) != 0) {
        int64_t mapped = map_memory(addr, 0, 0, length, access_of(prot),
                                    AETHER_MAP_ANONYMOUS | placement);
        return mapped < 0 ? failed(__aether_errno((int)mapped))
                          : (void *)(uintptr_t)mapped;
    }

    /* A plain file is asked for as pages that arrive on the fault that wants
       them, which is the whole of what the file's own bytes are before a
       program touches them: a library of two hundred megabytes is read a page
       at a time as it is used, and the pages nothing uses are never read at
       all. The copy below is still the answer for everything the server will
       not page -- a reservation, an object of its own, a file whose bytes are
       already in memory -- and for a table with no room left in it, which is a
       slower mapping rather than a failed one. */
    aether_handle_t memory = 0;
    bool paged = false;
    uint32_t file_access = 0;
    const uint32_t read_write = AETHER_PROT_READ | AETHER_PROT_WRITE;
    uint32_t copy_access = read_write;
    int error = 0;
    if (!anonymous && (prot != PROT_NONE || (flags & MAP_PRIVATE) != 0)) {
        uint32_t ceiling = access_of(prot);
        if ((flags & MAP_PRIVATE) != 0)
            ceiling = AETHER_PROT_READ | AETHER_PROT_EXECUTE;
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_MAP_FILE,
            .arguments = {
                (uint64_t)(uint32_t)fd, (uint64_t)offset, (uint64_t)len,
                ceiling,
                (flags & MAP_SHARED) != 0 ? AETHER_POSIX_MAP_FILE_SHARED : 0}};
        struct aether_posix_control request = control;
        aether_handle_t object = 0;
        int asked = __aether_posix_request(&control, 0, 0, NULL, &object);
        if (asked == EACCES && (flags & MAP_PRIVATE) != 0 &&
            (prot & PROT_EXEC) == 0) {
            ceiling = AETHER_PROT_READ;
            request.arguments[AETHER_POSIX_MAP_FILE_PROTECTIONS] = ceiling;
            asked = __aether_posix_request(&request, 0, 0, NULL, &object);
        }
        if (asked == 0 && object != 0) {
            memory = object;
            paged = true;
            file_access = ceiling;
        }
        if (asked == EACCES)
            return failed(asked);
    }
    if (!paged) {
        if (!anonymous && !copyable(flags, prot))
            return failed(ENOSYS);
        aether_handle_t source = 0;
        uint64_t used = 0;
        if (!anonymous && (flags & MAP_PRIVATE) != 0) {
            uint64_t capacity;
            uint32_t source_access;
            if (__aether_file_memory(fd, 0, &source, &used, &capacity,
                                     &source_access) == 0) {
                if ((source_access & AETHER_PROT_EXECUTE) != 0)
                    copy_access |= AETHER_PROT_EXECUTE;
                uint64_t end = (used + AETHER_PAGE_SIZE - 1) &
                               ~(uint64_t)(AETHER_PAGE_SIZE - 1);
                if (end > capacity)
                    end = capacity;
                if ((uint64_t)offset < end &&
                    length <= end - (uint64_t)offset &&
                    (access_of(prot) & ~copy_access) == 0) {
                    int64_t view =
                        map_memory(addr, source, (size_t)offset, length,
                                   copy_access, placement | AETHER_MAP_PRIVATE);
                    if (view >= 0) {
                        (void)aether_destroy_handle(source);
                        int result = aether_protect(0, (uint64_t)view, length,
                                                    access_of(prot));
                        if (result != AETHER_OK) {
                            (void)aether_unmap(0, (uint64_t)view, length);
                            return failed(__aether_errno(result));
                        }
                        return (void *)(uintptr_t)view;
                    }
                    if (view != AETHER_NOT_SUPPORTED) {
                        (void)aether_destroy_handle(source);
                        return failed(__aether_errno((int)view));
                    }
                }
                if ((source_access & AETHER_PROT_EXECUTE) == 0) {
                    (void)aether_destroy_handle(source);
                    source = 0;
                }
            }
        }
        int64_t object = aether_memory_create(length, copy_access);
        if (object < 0) {
            if (source != 0)
                (void)aether_destroy_handle(source);
            return failed(__aether_errno((int)object));
        }
        memory = (aether_handle_t)object;
        if (source != 0) {
            /* Copy from the same object that supplied the protection ceiling.
               A private memfd view may change protections independently. */
            uint64_t available =
                (uint64_t)offset < used ? used - (uint64_t)offset : 0;
            size_t bytes = available < length ? (size_t)available : length;
            if (bytes != 0)
                error = __aether_errno(aether_memory_copy(
                    source, (uint64_t)offset, memory, 0, bytes));
            (void)aether_destroy_handle(source);
        } else if (!anonymous) {
            int64_t window =
                aether_map_any(0, (uint64_t)memory, 0, length,
                               AETHER_PROT_READ | AETHER_PROT_WRITE);
            if (window < 0)
                error = __aether_errno((int)window);
            else {
                error = fill_from_file(memory, length, fd, offset, window);
                int released = aether_unmap(0, (uint64_t)window, length);
                if (error == 0 && released != AETHER_OK)
                    error = __aether_errno(released);
            }
        }
        if (error == 0 && (prot & PROT_EXEC) != 0 &&
            (copy_access & AETHER_PROT_EXECUTE) == 0) {
            int sealed = aether_memory_seal(memory);
            if (sealed != AETHER_OK)
                error = __aether_errno(sealed);
        }
    }

    /* Anonymous mappings need a writable ceiling for later mprotect changes. */
    const int closed = prot == PROT_NONE;
    uint32_t access =
        closed || (anonymous && (prot & PROT_EXEC) == 0)
            ? AETHER_PROT_READ | (anonymous ? AETHER_PROT_WRITE : 0)
            : access_of(prot);
    if (!anonymous && (flags & MAP_PRIVATE) != 0 && !closed &&
        (prot & PROT_EXEC) == 0)
        access |= AETHER_PROT_WRITE;
    /* Executable private file mappings can switch between writable and
       executable permissions after relocation. Their backing stays COW. */
    if (paged && (flags & MAP_PRIVATE) != 0)
        access |= file_access | AETHER_PROT_WRITE;
    if ((copy_access & AETHER_PROT_EXECUTE) != 0)
        access = copy_access;

    int64_t placed = (int64_t)(intptr_t)-1;
    if (error == 0) {
        uint32_t backing = anonymous ? AETHER_MAP_SHARED
                           : paged && (flags & MAP_PRIVATE) != 0
                               ? AETHER_MAP_PRIVATE
                               : 0;
        placed =
            map_memory(addr, memory, 0, length, access, placement | backing);
        if (placed < 0)
            error = __aether_errno((int)placed);
    }

    if (error == 0 && (closed || access != access_of(prot))) {
        int result =
            aether_protect(0, (uint64_t)placed, length, access_of(prot));
        if (result != AETHER_OK) {
            (void)aether_unmap(0, (uint64_t)placed, length);
            error = __aether_errno(result);
        }
    }

    /* What keeps the mapping alive is the mapping: the object is not needed
       after it, and this is the only handle to it. A paged object is kept
       alive the same way -- the pages the mapping has, and the pager's own
       hold, are what it is while it lasts. */
    (void)aether_destroy_handle(memory);

    if (error != 0)
        return failed(error);
    if (paged && (flags & MAP_SHARED) != 0 && (prot & PROT_WRITE) != 0)
        (void)__aether_window_record_file((uintptr_t)placed, length, fd,
                                          (uint64_t)offset);
    return (void *)(uintptr_t)placed;
}
libc_hidden_def(__mmap) weak_alias(__mmap, mmap);
