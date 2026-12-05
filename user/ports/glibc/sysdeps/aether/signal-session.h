/* The signal session: this thread's conversation with the signal server.

   A signal is not delivered to a process here the way a kernel delivers one.
   There is no kernel path that interrupts a program because a number is
   pending: the server keeps the mask, the actions and the pending set for every
   program, and hands a signal over when the program asks for it. What asks is
   an *interrupt* -- `aether_interrupt_configure` registers a gate and an entry
   point, and the kernel calls that entry point when the server has told this
   thread there is something waiting. So the shape is a handshake: the server
   raises the thread, the trampoline takes signals until there are none left,
   calls each one's handler, and returns.

   Everything here is per thread, because that is what a signal mask is: two
   threads of one program have different masks, different pending sets and
   different sessions, and the server keys its side by thread identifier for
   exactly that reason.

   What is *not* per thread is the action table. A handler installed by one
   thread is installed for the program, and the server holds it there; this file
   never keeps a handler of its own.

   There is no session in the loader. `signalfd` reads one, so `signalfd.c` is
   built for the library only and asks this file directly -- which is possible
   because this file is in the library and not in a shared object of its own. */

#ifndef _AETHER_SIGNAL_SESSION_H
#define _AETHER_SIGNAL_SESSION_H 1

#include <signal.h>
#include <stdint.h>

#include <aether/signal.h>

/* Connect this thread to the signal server, if it is not connected.
   `mask` is the set it should start blocked with, and `inherit` asks for the
   mask the program was started with rather than for `mask` -- which is what a
   thread made by `pthread_create` is owed. An answer of `ENOSYS` means this
   system has no signal server, and it is remembered: a program that has been
   told once is not told again on every call. */
int __aether_signal_init(uint64_t mask, int inherit);
void __aether_signal_thread_exit(void) attribute_hidden;

/* The set this thread has blocked, as the server last reported it. Reading it
   is not a request, which is what makes it usable in the trampoline. */
uint64_t __aether_signal_mask(void);

/* How many times this thread has been raised for a signal, and how many of
   them were signals a handler actually ran for. The two are read before and
   after a wait: a count that moved is what says the wait was ended by a
   signal, which is the `EINTR` every blocking call here reports. */
uint64_t __aether_signal_notified(void);
uint64_t __aether_signal_caught(void);
/* Handlers without SA_RESTART, used by waits that POSIX permits restarting. */
uint64_t __aether_signal_nonrestart(void);
uint32_t __aether_signal_depth(void);

/* `sigaction`, `sigprocmask`, `kill`, `tgkill`, `sigpending` and `sigsuspend`,
   each one request. `previous` and `set` may be null in the ways the calls
   allow. */
int __aether_signal_action(int number, const struct sigaction *action,
                           struct sigaction *previous);
int __aether_signal_mask_request(int how, const sigset_t *set,
                                 sigset_t *previous);
int __aether_signal_send(int pid, uint64_t identifier, int number);
int __aether_signal_pending(sigset_t *set);
int __aether_signal_altstack(const stack_t *stack, stack_t *previous);
int __aether_signal_suspend(const sigset_t *set);

/* The two questions a signalfd is made of: what is waiting to be asked for,
   and taking one of them. They are separate because they are asked at
   different moments -- whether there is anything to read is asked over and
   over while a program waits, and taking something happens once, when there
   is. */
int __aether_signal_waiting(uint64_t *waiting);
/* The number of the signal taken, and where it came from as
   `AETHER_SIGNAL_SOURCE` lays it out -- the same description a handler is
   handed, because a reader that takes a signal without one is owed it too. */
int __aether_signal_accept(uint64_t mask, unsigned int *number,
                           uint64_t *source);

/* A child of a fork inherits the memory and none of the session: the queue, the
   channel and the interrupt registration all belong to a thread of the parent.
   This drops them and connects the child's own thread, keeping the mask the
   parent had -- which POSIX says the child inherits. Called from the child's
   half of `fork`, after its connection exists. */
void __aether_signal_fork_child(uint32_t depth);

#endif /* _AETHER_SIGNAL_SESSION_H */
