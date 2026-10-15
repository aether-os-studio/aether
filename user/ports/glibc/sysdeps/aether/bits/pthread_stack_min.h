/* The smallest stack a thread may be given.

   The number is a C library's to choose, as the constant's own comment in
   glibc's Linux port says, because it is not a kernel limit -- it is the
   smallest amount of stack the library is willing to promise that its own
   startup path, the signal frames it builds and the unwinder it links against
   can all fit into. What a thread costs to *create* is separate and is not
   this: `pthread_attr_setstacksize` is a promise about address space.

   Sixteen kilobytes is what glibc uses on Linux and is not a coincidence
   there: it is four pages of 4 KiB, which is this machine's page size too
   (`AETHER_PAGE_SIZE`), so a thread's stack is a whole number of pages with
   one page of guard below it. */

#define PTHREAD_STACK_MIN 16384
