/* Cloning a thread, which is how `pthread_create` makes one.

   glibc's own file of this name reaches the kernel twice: `clone3` where the
   machine has it, `clone` otherwise. Neither instruction exists here. A thread
   is made by handing the kernel a structure that names an entry point, a stack
   and an argument, and the thread that comes back is *stopped* until it is
   released -- so the shape of a create is not Linux's, but the order the
   caller sees is.

   That order is what the flags are about, and it is worth being exact, because
   `pthread_create` is written on it. On Linux the child is running before the
   call returns and the number it was given was written into the parent's
   memory by the kernel on the way (CLONE_PARENT_SETTID); here the child is not
   running until this file releases it, so the number is read back with
   `aether_thread_info` and written where the caller asked, and only then is
   the thread let go. Either way `pd->tid` is the thread's number by the time
   the caller looks.

   The third flag the caller sets is CLONE_CHILD_CLEARTID, and it is the one
   that cannot be done here at all: Linux's kernel watches the word and writes
   zero into it as the thread's last act, and there is no watcher on this
   system. The thread clears the word itself instead -- see `__aether_exit` in
   `lowlevel.c`, which is where a thread ends and where the child is told which
   word to clear. */

#include <sysdep.h>

#include <errno.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>

#include <aether/syscall.h>
#include <aether/thread.h>
#include <aether/types.h>

#include <clone3.h>
#include <clone_internal.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "signal-session.h"

/* What the new thread needs and cannot be handed in a register.

   It lies at the top of the stack the child is given, above the point that
   stack grows down from, so the parent writes it before the thread exists and
   the child reads it as its first act. The stack is the child's and the
   parent's at once -- a new thread shares this address space -- which is what
   makes that write visible without a request to anybody.

   The handle is the one the create call returns. It is the only reference to
   the thread that anyone holds, and a thread may close its own, so the child
   is handed it and closes it on the way out; see `__aether_exit`. */
struct aether_clone_call {
    int (*function)(void *);
    void *argument;
    uint64_t tls;
    int *child_tid;
    aether_handle_t handle;
    uint64_t signal_mask;
};

/* The trampoline reads the field by offset, which is two pointer-sized slots
 * wide on every ABI this port is built for. */
_Static_assert(offsetof(struct aether_clone_call, tls) == 2 * sizeof(void *),
               "thread trampoline TLS offset");
extern void __aether_thread_clone_start(void) attribute_hidden;
void __aether_thread_clone_child(void *pointer) attribute_hidden;

/* The assembly entry has installed TLS before any C or dynamic-linker code. */
void __aether_thread_clone_child(void *pointer) {
    struct aether_clone_call *call = pointer;
    __aether_clear_child_tid = call->child_tid;
    __aether_thread_handle = call->handle;
    /* Register with the creator's mask before NPTL restores its saved mask.
       A lazy connection with the process's exec mask could take a pending
       process signal during that restore, before the new mask is installed. */
    if (__aether_signal_init(call->signal_mask, 0) != 0)
        __aether_exit(127);
    __aether_exit(call->function(call->argument));
}

int __aether_clone_thread(struct clone_args *cl_args, int (*func)(void *),
                          void *arg) {
    if (cl_args == NULL || func == NULL)
        return __aether_finish(EINVAL);

    /* The rest of the flags that ask for something to be *shared* -- the file
       descriptors, the working directory, the signal handlers, the thread
       group -- are already true of every thread here and need no counterpart.
       What is not on this list is refused, so that a caller asking for
       something this cannot do is told rather than handed a thread that is
       missing it.

       The two that are not about sharing are the two a thread cannot be made
       without: it has to run in this address space, because the record below
       is in it and so is everything the entry point will touch, and it has to
       be given a thread pointer, because the kernel starts one with no `%fs`
       at all and nothing later can say what it should have been. */
    const uint64_t required = CLONE_VM | CLONE_FS | CLONE_FILES |
                              CLONE_SIGHAND | CLONE_THREAD | CLONE_SETTLS;
    const uint64_t served = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SYSVSEM |
                            CLONE_SIGHAND | CLONE_THREAD | CLONE_SETTLS |
                            CLONE_PARENT_SETTID | CLONE_CHILD_SETTID |
                            CLONE_CHILD_CLEARTID;
    if ((cl_args->flags & ~served) != 0 || cl_args->exit_signal != 0 ||
        (cl_args->flags & required) != required || cl_args->set_tid_size != 0)
        return __aether_finish(ENOSYS);

    if (cl_args->stack == 0 ||
        cl_args->stack_size < sizeof(struct aether_clone_call) + 16)
        return __aether_finish(EINVAL);

    /* The record goes at the top of the block and the child's stack tops out
       below it, so the two never meet: the stack grows down from the record's
       first byte and the record is above every byte it will use. */
    uintptr_t base = (uintptr_t)(cl_args->stack + cl_args->stack_size -
                                 sizeof(struct aether_clone_call)) &
                     ~(uintptr_t)15;
    struct aether_clone_call *call = (struct aether_clone_call *)base;
    call->function = func;
    call->argument = arg;
    call->tls = cl_args->tls;
    call->child_tid = (cl_args->flags & CLONE_CHILD_CLEARTID) != 0
                          ? (int *)(uintptr_t)cl_args->child_tid
                          : NULL;
    call->handle = AETHER_INVALID_HANDLE;
    call->signal_mask = __aether_signal_mask();

    struct aether_thread_options options = {
        .address_space = AETHER_CURRENT_SPACE,
        .handle_space = AETHER_CURRENT_SPACE,
        .entry = (uint64_t)(uintptr_t)__aether_thread_clone_start,
        .stack = aether_thread_entry_stack(base),
        .argument = (uint64_t)(uintptr_t)call,
        .cpu = AETHER_CPU_ANY,
    };
    int64_t handle = aether_thread_create(&options);
    if (handle < 0)
        return __aether_finish(__aether_errno((int)handle));
    call->handle = (aether_handle_t)handle;

    /* NPTL may request explicit attributes after clone; by default new
       pthreads inherit the creating thread's policy and static priority. */
    struct aether_thread_scheduler scheduling;
    int scheduled = (int)aether_call6(AETHER_SYS_THREAD_SCHEDULER_INFO,
                                      AETHER_CURRENT_THREAD,
                                      (uintptr_t)&scheduling, 0, 0, 0, 0);
    if (scheduled == AETHER_OK)
        scheduled = (int)aether_call6(
            AETHER_SYS_THREAD_SCHEDULER, (aether_handle_t)handle,
            scheduling.policy, scheduling.priority, 0, 0, 0);
    if (scheduled != AETHER_OK) {
        (void)aether_destroy_handle((aether_handle_t)handle);
        return __aether_finish(__aether_errno(scheduled));
    }
    struct aether_thread_info info;
    if (aether_thread_info((aether_handle_t)handle, &info) != AETHER_OK) {
        (void)aether_destroy_handle((aether_handle_t)handle);
        return __aether_finish(EIO);
    }
    int tid = (int)info.identifier;
    if ((cl_args->flags & CLONE_PARENT_SETTID) != 0 && cl_args->parent_tid != 0)
        *(int *)(uintptr_t)cl_args->parent_tid = tid;
    if ((cl_args->flags & CLONE_CHILD_SETTID) != 0 && cl_args->child_tid != 0)
        *(int *)(uintptr_t)cl_args->child_tid = tid;

    /* The thread has been standing still since it was made and this is the
       only thing that starts it, so both words above are in place before the
       child can read either. */
    int released = aether_unblock_thread((aether_handle_t)handle);
    if (released != AETHER_OK) {
        (void)aether_destroy_handle((aether_handle_t)handle);
        return __aether_finish(__aether_errno(released));
    }
    return tid;
}

int __clone_internal(struct clone_args *cl_args, int (*func)(void *),
                     void *arg) {
    return __clone3(cl_args, sizeof(*cl_args), func, arg);
}
libc_hidden_def(__clone_internal);
