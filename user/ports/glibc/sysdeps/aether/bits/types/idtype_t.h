/* What `waitid` is asked to match on.

   The first three values are POSIX's and their order is not negotiable: an
   idtype_t travels into `waitid` and out of nothing, so the only thing that
   matters is that the three agree with what every other system calls them.
   They do -- P_ALL is 0, P_PID is 1, P_PGID is 2 -- because the enumeration
   starts at zero and lists them in that order.

   P_PIDFD is the fourth, and it is here because the posix server has the thing
   it names: `AETHER_POSIX_PIDFD_OPEN` is a request in <aether/posix.h>, so
   there is a pid file descriptor to wait on. Leaving the constant out would
   not make the feature absent -- it would make the programs that use it fail
   to compile, which is a worse way to find out. */

#ifndef __idtype_t_defined
#define __idtype_t_defined

typedef enum {
    P_ALL,   /* Wait for any child.  */
    P_PID,   /* Wait for specified process.  */
    P_PGID,  /* Wait for members of process group.  */
    P_PIDFD, /* Wait for the child referred by the PID file
            descriptor.  */
} idtype_t;

#endif
