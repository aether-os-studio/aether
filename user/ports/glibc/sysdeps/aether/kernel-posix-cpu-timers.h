/* How a CPU-time clock is named in a `clockid_t`.

   The three fields inside the identifier are the kernel interface's, not
   glibc's: the top 29 bits are a pid, bit 2 says thread or process and bits 1
   and 0 say profiling, virtual or scheduling time. Nothing about Aether
   changes what those bits mean, because the code that builds and takes apart
   these values is glibc's `clock_gettime` family and it has to agree with the
   numbers a program that made its own `clockid_t` will hand it.

   The one thing worth saying plainly is that the *name* is Linux's and the
   computation is Linux's, but the answer does not come from a kernel here:
   `clock_gettime` is a message to the posix server, and whether it has an
   answer for a thread clock is a question for that server rather than for
   these macros. */

/*
  Parameters for the Linux kernel ABI for CPU clocks, the bit fields within
  a clockid:

  - The most significant 29 bits hold either a pid or a file descriptor.
  - Bit 2 indicates whether a cpu clock refers to a thread or a process.
  - Bits 1 and 0 give the type: PROF=0, VIRT=1, SCHED=2, or FD=3.
  - A clockid is invalid if bits 2, 1, and 0 are all set.
 */

#define CPUCLOCK_PID(clock) ((pid_t) ~((clock) >> 3))
#define CPUCLOCK_PERTHREAD(clock)                                              \
    (((clock) & (clockid_t)CPUCLOCK_PERTHREAD_MASK) != 0)
#define CPUCLOCK_PID_MASK 7
#define CPUCLOCK_PERTHREAD_MASK 4
#define CPUCLOCK_WHICH(clock) ((clock) & (clockid_t)CPUCLOCK_CLOCK_MASK)
#define CPUCLOCK_CLOCK_MASK 3
#define CPUCLOCK_PROF 0
#define CPUCLOCK_VIRT 1
#define CPUCLOCK_SCHED 2
#define CPUCLOCK_MAX 3

static inline clockid_t make_process_cpuclock(unsigned int pid,
                                              clockid_t clock) {
    return ((~pid) << 3) | clock;
}

static inline clockid_t make_thread_cpuclock(unsigned int tid,
                                             clockid_t clock) {
    return make_process_cpuclock(tid, clock | CPUCLOCK_PERTHREAD_MASK);
}

#define PROCESS_CLOCK make_process_cpuclock(0, CPUCLOCK_SCHED)
#define THREAD_CLOCK make_thread_cpuclock(0, CPUCLOCK_SCHED)
