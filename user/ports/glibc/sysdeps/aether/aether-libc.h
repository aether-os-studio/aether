/* Internal helpers shared by the Aether port's C files.

   Not installed: only the port's own sources include it, and it names things
   the port keeps to itself. The one thing here that every file needs is the
   translation from an operation's answer to a value `errno` may hold. */

#ifndef _AETHER_LIBC_H
#define _AETHER_LIBC_H 1

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <aether/posix.h>
#include <aether/types.h>

/* The error an Aether operation's result means as an errno code, or 0.

   Two families arrive here and they are different in kind. The kernel's own
   codes are small negatives (`AETHER_INVALID` through `AETHER_NOT_SUPPORTED`,
   in <aether/types.h>); the posix server answers with its own, which start at
   -256 and describe things a kernel has no word for -- a name that is too
   long, a move between two filesystems, a connection that was refused.

   The default matters more than any case: an unrecognised code becomes EIO
   rather than being passed through. A code this function has not been taught
   is a protocol the port does not know, and a program that read it as a
   positive value would take a failure for a success. */
int __aether_errno(int result);

int __aether_lock_range(const void *address, size_t length) attribute_hidden;

/* What a thread is told about itself when it is made, because nothing else
   can tell it afterwards.

   `__aether_clear_child_tid` is the word CLONE_CHILD_CLEARTID names: Linux's
   kernel writes zero into it when the thread ends and there is no watcher
   here, so the thread does it itself as the first thing `__aether_exit` does.
   `__aether_thread_handle` is the handle the create call returned, which is
   the only reference to the thread that anyone holds and which the thread
   gives up on the way out for the same reason -- see `clone-internal.c` for
   both and `__aether_exit` for what is done with them.

   They are thread-local and not fields of a descriptor because there is no
   field for either, and because `__aether_exit` is written below the thread
   library and cannot reach one.

   In the loader they are not thread-local, and that is not a shortcut: `ld.so`
   may carry no TLS access at all. A thread-local there is an initial-exec
   reference, which leaves `R_X86_64_GOTTPOFF` in the loader and makes the
   linker mark it `DF_STATIC_TLS` -- and `elf_get_dynamic_info` asserts that a
   loader relocating *itself* has no `DT_FLAGS` beyond `DF_BIND_NOW`, which it
   does inside `_dl_start`, before anything can be reported. It is
   `RTLD_PRIVATE_ERRNO`'s rule read again: the loader has one thread, so there
   is nothing for these two words to be per-thread *of*.

   Zero in both is the main thread's answer, and it is the right one: the
   thread the program is started with has no handle of its own to close, and
   it was not made by a call that asked for a word to be cleared. */
#if IS_IN(rtld)
#define AETHER_THREAD_LOCAL
#else
#define AETHER_THREAD_LOCAL __thread
#endif
extern AETHER_THREAD_LOCAL int *__aether_clear_child_tid;
extern AETHER_THREAD_LOCAL aether_handle_t __aether_thread_handle;

/* Hold a signal handler out of a section of this thread's own work, and let it
   in again.

   A handler runs on the frame it interrupted, so one that asks for something
   that frame is holding -- the posix connection's lock, which every request
   and every answer takes -- waits for a frame that cannot run until the
   handler returns, and the program stops for good. Entering the gate is what
   the kernel reads to defer delivery to this thread, and leaving it is where a
   delivery that arrived in between is made, so a section a handler must not
   run inside is written as this pair around it. */
void __aether_signal_hold(void);
void __aether_signal_release(void);

#endif /* aether-libc.h */
