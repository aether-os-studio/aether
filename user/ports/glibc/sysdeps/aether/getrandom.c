/* Entropy, and the four hooks the rest of the library expects around it.

   On Linux this call is a system call with a vDSO in front of it, and the vDSO
   is why Linux's directory has a second header beside the file: the state the
   kernel keeps for a thread has to be released when the thread ends and reset
   in the child after a fork, and there are hooks for both. Here there is
   nothing to keep. `AETHER_INFO_RANDOM` is a kernel call that answers with
   bytes (at most `AETHER_INFO_RANDOM_MAX` of them, which is why the fill is a
   loop) and remembers nothing between calls, so the three hooks are defined as
   the no-ops they are rather than left as bare declarations: a caller that
   reads `__getrandom_fork_subprocess` and finds an empty function has been
   told the truth, which is that the child shares nothing of the parent's
   entropy state because there is none.

   This is the fill the mlibc port makes (`user/ports/mlibc/sysdeps/random.c`),
   which is the port's translation of the same kernel call, and the borrowings
   that matter are its two rules: a request larger than the kernel will take is
   broken up rather than refused, and a *short* answer is a failure rather than
   a smaller success -- a buffer that is half entropy and half whatever was in
   it is worse than no answer, because nothing downstream can tell. */

#include <errno.h>
#include <limits.h>
#include <sys/random.h>
#include <unistd.h>

#include <aether/info.h>
#include <aether/syscall.h>

#include "aether-libc.h"
#include "getrandom-internal.h"

/* The three hooks, which do nothing and say why above. The signatures are
   `getrandom-internal.h`'s; on Linux the last two take the thread descriptor
   because the state hangs off it, and here the pointer is not used at all. */
void __getrandom_vdso_release(void *curp) { (void)curp; }
void __getrandom_reset_state(void *curp) { (void)curp; }
void __getrandom_fork_subprocess(void) {}

/* The kernel refused the request itself -- the selector, the length or the
   buffer -- which from a program's side is a fault in what it asked for. The
   rest of the kernel's codes are the usual ones and `__aether_errno` knows
   them. */
static int random_error(int64_t result) {
    if (result == AETHER_INVALID || result == AETHER_DENIED ||
        result == AETHER_NOT_FOUND)
        return EFAULT;
    return __aether_errno((int)result);
}

ssize_t __getrandom(void *buffer, size_t length, unsigned int flags) {
    /* Only the flags that are known are accepted, which is what Linux does
       with a bit it does not recognise. The three it does recognise are all
       about *waiting*, and the source here is one source: the blocking pool
       `GRND_RANDOM` asks for and the pool `GRND_INSECURE` is allowed to be
       weaker than are the same call, so asking for either is answered from it
       rather than refused -- the bytes are the ones Linux would have given. */
    if ((flags & ~(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE)) != 0) {
        __set_errno(EINVAL);
        return -1;
    }
    /* A length the return value cannot express is refused before the fill
       starts, because a program cannot be told about it afterwards. */
    if (length > SSIZE_MAX) {
        __set_errno(EINVAL);
        return -1;
    }

    unsigned char *bytes = buffer;
    size_t filled = 0;
    while (filled < length) {
        size_t chunk = length - filled < AETHER_INFO_RANDOM_MAX
                           ? length - filled
                           : AETHER_INFO_RANDOM_MAX;
        int64_t taken;
        for (;;) {
            taken = aether_get_kernel_info(AETHER_INFO_RANDOM, 0,
                                           bytes + filled, chunk);
            if (taken != AETHER_BUSY)
                break;
            /* This is the one flag that changes what the call does. The
               kernel's `BUSY` means the answer is not ready yet, which is the
               state `GRND_NONBLOCK` is a request not to wait in. */
            if (flags & GRND_NONBLOCK) {
                if (filled != 0)
                    return (ssize_t)filled;
                __set_errno(EAGAIN);
                return -1;
            }
            aether_yield();
        }

        /* A failure after some bytes have been handed over returns those
           bytes: they are entropy and must not be thrown away, and a short
           answer is what Linux itself returns from an interrupted call. What
           is *not* done is returning a short answer for a short *fill* below,
           where nothing has failed and the number would be a lie. */
        if (taken < 0) {
            if (filled != 0)
                return (ssize_t)filled;
            __set_errno(random_error(taken));
            return -1;
        }
        if (taken != (int64_t)chunk) {
            if (filled != 0)
                return (ssize_t)filled;
            __set_errno(EIO);
            return -1;
        }
        filled += chunk;
    }
    return (ssize_t)filled;
}
libc_hidden_def(__getrandom) weak_alias(__getrandom, getrandom);
