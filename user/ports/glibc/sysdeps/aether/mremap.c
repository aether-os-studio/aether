/* `mremap`, which is a window on shared memory grown or moved.

   The call has two halves and only one of them is here. A window this library
   made itself -- a memfd mapped shared, which is every Wayland client's buffer
   and the compositor's view of one -- is written down when it is made, so the
   object and the offset and the access are all to hand and the window can be
   made bigger without a copy: a second mapping of the same object at the same
   offset *is* the same pages, and the old mapping is given up once the new one
   is there. That is the half a shared-memory pool cannot work without, and it
   is what `wayland-shm.c` asks for when a client's buffer grows: libwayland
   takes its `mremap` path whenever the macro is defined, which it is.

   Everything else is refused, as it was before there was a table. A mapping
   this library made as a *copy* of a file has no object behind it to map a
   second time, and a mapping of a card's buffer is the device's and not the
   program's to move. Answering those with a copy would be a window that stops
   being a window at the moment it is grown -- the silent wrong answer this
   port has refused since the file was written.

   `ENOSYS` and not `EINVAL`: the flags and the lengths are real and the
   operation is not here. */

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/mman.h>

#include <aether/posix.h>
#include <aether/syscall.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-window.h"

static void *failed(int error) {
    (void)__aether_finish(error);
    return MAP_FAILED;
}

void *__mremap(void *address, size_t old_length, size_t new_length, int flags,
               ...) {
    if (address == NULL || new_length == 0 ||
        ((uintptr_t)address & (AETHER_PAGE_SIZE - 1)) != 0)
        return failed(EINVAL);
    const int understood = MREMAP_MAYMOVE | MREMAP_FIXED;
    if ((flags & ~understood) != 0)
        return failed(EINVAL);
    void *target = NULL;
    if ((flags & MREMAP_FIXED) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        target = va_arg(arguments, void *);
        va_end(arguments);
        if (target == NULL || ((uintptr_t)target & (AETHER_PAGE_SIZE - 1)) != 0)
            return failed(EINVAL);
    }
    if (old_length > SIZE_MAX - (AETHER_PAGE_SIZE - 1) ||
        new_length > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
        return failed(ENOMEM);
    /* A mapping is whole pages, so both lengths are rounded the way the
       mapping that was made was rounded. */
    const size_t was =
        (old_length + AETHER_PAGE_SIZE - 1) & ~(AETHER_PAGE_SIZE - 1);
    const size_t now =
        (new_length + AETHER_PAGE_SIZE - 1) & ~(AETHER_PAGE_SIZE - 1);
    struct aether_window window;
    if (!__aether_window_find((uintptr_t)address, was, &window))
        return failed(ENOSYS);
    /* What is there is not what the caller said is there: a mapping is whole
       pages and the caller's `old_length` is the length it asked for, which
       for a shared pool is the file's own size. Both ends are compared against
       what was mapped, because that is what has to be given up. */
    if (now == window.length)
        return address;
    if (now < window.length) {
        /* Smaller is the same window with less of it: the tail goes back and
           what is left is where it was. */
        int result = aether_unmap(0, (uint64_t)(uintptr_t)address + now,
                                  window.length - now);
        if (result != AETHER_OK)
            return failed(__aether_errno(result));
        __aether_window_move((uintptr_t)address, (uintptr_t)address, now);
        return address;
    }
    /* Bigger needs somewhere to grow into, and only a caller that said the
       mapping may move has said it does not mind where. */
    if ((flags & (MREMAP_MAYMOVE | MREMAP_FIXED)) == 0)
        return failed(ENOMEM);
    int64_t placed;
    if ((flags & MREMAP_FIXED) != 0) {
        /* `MREMAP_FIXED` names the address, and whatever is there goes -- the
           same promise `MAP_FIXED` makes, which is why the mapping is given up
           before the new one is laid over it. */
        (void)aether_unmap(0, (uint64_t)(uintptr_t)target, now);
        /* What was at the target is gone with it, and so is its record --
           unless the target is this window's own address, which is the record
           this call is still using. See `aether-window.h`. */
        if ((uintptr_t)target != (uintptr_t)address)
            __aether_window_forget((uintptr_t)target, now);
        int result =
            aether_map_fixed(0, (uint64_t)(uintptr_t)target, window.memory,
                             (size_t)window.offset, now, window.protections);
        placed = result == AETHER_OK ? (int64_t)(uintptr_t)target : result;
    } else {
        placed = aether_map_any(0, window.memory, (size_t)window.offset, now,
                                window.protections);
    }
    if (placed < 0)
        return failed(__aether_errno((int)placed));
    (void)aether_unmap(0, (uint64_t)(uintptr_t)address, window.length);
    __aether_window_move((uintptr_t)address, (uintptr_t)placed, now);
    return (void *)(uintptr_t)placed;
}
libc_hidden_def(__mremap) weak_alias(__mremap, mremap);
