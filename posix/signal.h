#ifndef POSIX_SIGNAL_H
#define POSIX_SIGNAL_H

#include "state.h"

void posix_signal_connect(struct posix_process *process,
                          const struct aether_posix_control *control,
                          const struct aether_completion *completion,
                          aether_handle_t reply);
void posix_signal_request(struct posix_process *process,
                          const struct aether_posix_control *control,
                          const struct aether_completion *completion);
/* `now` is the loop's monotonic read for the turn, passed in rather than taken
 * again: the named timers are counted on that same clock, and asking for it
 * here was a system call per armed timer per turn -- for a number the caller
 * already has. */
bool posix_signal_poll(struct posix_process *process, uint64_t now);
struct posix_process *posix_signal_owner(uint64_t tag);
void posix_signal_close(struct posix_process *process);
void posix_signal_inherit(struct posix_process *child,
                          struct posix_process *parent, bool forked);
void posix_signal_exec(struct posix_process *process);
/* Tell a child's parent that something has happened to it: either that it has
 * ended, which is what SIGCHLD is mostly for, or that it has stopped or started
 * again, which is the half a parent can ask not to be told about. */
bool posix_signal_child(struct posix_process *child, bool stopped);
void posix_signal_group(uint32_t group, unsigned int number);
int posix_signal_process(uint32_t pid, unsigned int number);
int posix_signal_io(int32_t owner, uint32_t uid, uint32_t euid, bool deliver);
/* The signal a process named for its parent's death, raised in it because that
 * is what has just happened. */
void posix_signal_parent_died(struct posix_process *child);

/* Whether this process has a signal waiting that it would be told about: one it
 * has not ignored and has not blocked, in a session that leaves it unblocked.
 */
bool posix_signal_announced(struct posix_process *process);
int posix_signal_timer_request(struct posix_process *process,
                               struct aether_posix_control *control,
                               aether_handle_t memory,
                               const struct aether_completion *completion,
                               uint32_t page_size);
/* The five calls that are about a timer the program made for itself: making
 * one, setting it, reading what it has left, deleting it, and asking how much
 * it has counted. */
int posix_signal_named_timer_request(struct posix_process *process,
                                     struct aether_posix_control *control,
                                     aether_handle_t memory,
                                     const struct aether_completion *completion,
                                     uint32_t page_size);
int posix_signal_suppressed(struct posix_process *process, uint64_t identifier,
                            unsigned int number, bool *suppressed);

#endif
