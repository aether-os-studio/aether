/* A read or a write of a stream done by the two ends themselves.
 *
 * A pipe or a socket is a ring both ends map (`aether/ring.h`), so a byte that
 * is already in it is a byte the program can have without a request. These
 * calls take it that way and hand back `-1` when the answer is one only the
 * server can give: a message queued on the ring, a ring this program has no
 * handle to, a descriptor that is not a stream at all. */

#ifndef _AETHER_STREAM_H
#define _AETHER_STREAM_H 1

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* 0 when the ring answered, an errno when the ring refused, and -1 when the
   caller is to make the request it would have made without this file. */
int __aether_stream_read(int descriptor, void *buffer, size_t size,
                         ssize_t *actual) attribute_hidden;
int __aether_stream_write(int descriptor, const void *buffer, size_t size,
                          ssize_t *actual) attribute_hidden;
struct msghdr;
int __aether_stream_message(int descriptor, const struct msghdr *message,
                            int flags, bool writing,
                            ssize_t *actual) attribute_hidden;

/* Readiness from a shared ring, mapped on first use; -1 requests a server
   probe. direction is AETHER_POSIX_STREAM_RING_READ or
   AETHER_POSIX_STREAM_RING_WRITE. */
int __aether_stream_readiness(int descriptor, uint32_t direction, int *ready,
                              int *hangup) attribute_hidden;
int __aether_socket_readiness(int descriptor, int writing, int *ready,
                              int *hangup, int *failed) attribute_hidden;

/* Read and write notification generations, or -1 for a server probe. */
int __aether_stream_stamp(int descriptor, uint64_t *stamp,
                          uint64_t *write_stamp) attribute_hidden;

/* Unread bytes in a stream's receive ring, without consuming its payload or
   ancillary data.  Returns -1 when this descriptor has no shared stream ring.
 */
int __aether_stream_pending(int descriptor, int *pending) attribute_hidden;

/* The rings a fork must not be taken across: the mappings are the parent's and
   the handles in them are the parent's handles. */
void __aether_stream_fork(void) attribute_hidden;

#endif /* _AETHER_STREAM_H */
