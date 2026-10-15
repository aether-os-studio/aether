/* Linux's, and the difference is the whole of the file: the generic
   `__sigset_t` is one `unsigned long` -- eight bytes -- where Linux's is an
   array of `_SIGSET_NWORDS`. Every mask this library gives the signal server
   or takes from it is one of these, and the retired libc's was the array. */

#ifndef ____sigset_t_defined
#define ____sigset_t_defined

#define _SIGSET_NWORDS (1024 / (8 * sizeof(unsigned long int)))
typedef struct {
    unsigned long int __val[_SIGSET_NWORDS];
} __sigset_t;

#endif
