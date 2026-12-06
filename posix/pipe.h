#ifndef POSIX_PIPE_H
#define POSIX_PIPE_H

#include "state.h"

struct posix_pipe;

/* One end of a byte stream, as a program holds it. */
struct posix_pipe_end {
    /* The pool these live in links them through here, which is why it comes
     * first: see `sessions.h`. */
    struct session_link link;
    struct posix_pipe *reads;
    struct posix_pipe *writes;
    aether_handle_t channel;
    uint64_t tag;
    /* How many streams list this end, which is how many are still to collect
     * it: one for a pipe end, two for a socket end. */
    unsigned int streams;
    _Atomic size_t references;
    _Atomic bool open;
    struct posix_pipe_end *closed_next;
    bool retired;
    /* Which ways of this end have been shut down. */
    bool shut_reads;
    bool shut_writes;
};

int posix_pipe_init(uint32_t page);
void posix_pipe_hold(struct posix_pipe_end *end);
/* Stop one direction of an end: the way it reads, the way it writes, or both.
 */
int posix_pipe_shutdown(struct posix_pipe_end *end, uint32_t how);
void posix_pipe_socket_options(struct posix_pipe_end *end, uint32_t options);
int posix_pipe_create(struct posix_process *process, uint32_t status,
                      uint32_t flags, uint32_t descriptors[2]);
/* Two ends that are each other's peer: both readable and writable, where what
 * one writes is what the other reads. */
int posix_socketpair_create(struct posix_process *process, uint32_t status,
                            uint32_t flags, uint32_t domain, uint32_t type,
                            uint32_t protocol, uint32_t descriptors[2]);
/* A stream one end of which is the server's. */
int posix_pipe_serve(struct posix_process *process, uint32_t status,
                     uint32_t flags, struct posix_pipe_end **source,
                     uint32_t *descriptor);
/* Put one thing into a stream the server holds the writing end of. */
bool posix_pipe_inject(struct posix_pipe_end *end, const void *bytes,
                       size_t length);
/* Put one *message* into a stream the server holds the writing end of. */
struct posix_message_source {
    uint32_t port;
    uint32_t groups;
    uint32_t pid;
    uint32_t uid;
    uint32_t gid;
};
bool posix_pipe_inject_message(struct posix_pipe_end *end, const void *bytes,
                               size_t length,
                               const struct posix_message_source *source);
/* The two ends of one connection, made but not handed to anybody. */
int posix_pipe_pair(struct posix_pipe_end **first,
                    struct posix_pipe_end **second);
/* One stream with an end at each side and only one of them usable: what is
 * written through `writing` comes out of `reading`, and nothing travels the
 * other way. */
int posix_pipe_simplex_pair(struct posix_pipe_end **reading,
                            struct posix_pipe_end **writing);
/* What a stream end is numbered by, which is what a descriptor on one reports
 * as its inode. */
uint64_t posix_pipe_inode(const struct posix_pipe_end *end);
/* A message: bytes, with the descriptors and the control data that travel with
 * them, which is what sendmsg and recvmsg move. */
/* Whether a message put into this ring would go now. */
bool posix_pipe_writable(const struct posix_pipe *ring);
/* Whether a send of this many bytes through this descriptor would go now, which
 * is whether the ring holds that much less than it can. */
bool posix_pipe_room_ready(struct posix_process *process, uint64_t descriptor,
                           uint64_t payload);
/* Whether a read or a write on this stream would return now, which is the
 * question poll is built on and the one thing a probe must not answer by
 * trying: see the note on POLL_FD in `aether/posix.h`. */
int posix_pipe_poll_fd(struct posix_process *process,
                       struct aether_posix_control *control);
/* Shared-ring notification generations, including changes between probes. */
void posix_pipe_stamp(struct posix_process *process, uint64_t descriptor,
                      uint64_t *read_stamp, uint64_t *write_stamp);
/* The ring a stream's bytes are in, as a memory handle in the asking program's
 * own handle space, which is what a program maps to read and write the stream
 * itself rather than through this service. */
int posix_pipe_stream_ring(struct posix_process *process,
                           struct aether_posix_control *control);
int posix_pipe_send_message(struct posix_process *process,
                            struct aether_posix_control *control,
                            aether_handle_t memory,
                            const struct aether_completion *completion,
                            uint32_t page);
int posix_pipe_receive_message(struct posix_process *process,
                               struct aether_posix_control *control,
                               aether_handle_t memory,
                               const struct aether_completion *completion,
                               uint32_t page);
/* Whether the stream a waiting receive named has a message waiting for it,
 * which is what that request is waiting on. */
bool posix_pipe_message_ready(struct posix_process *process,
                              uint64_t descriptor);
void posix_pipe_close(struct posix_pipe_end *end);
int posix_pipe_send_memory(struct posix_pipe_end *, aether_handle_t, uint64_t,
                           size_t, size_t *);
int posix_pipe_pending(const struct posix_description *, int32_t *);
void posix_pipe_observe(struct aether_queue_wait *wait);
bool posix_pipe_poll(uint64_t now);

#endif
