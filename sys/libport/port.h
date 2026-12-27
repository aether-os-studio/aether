#pragma once
#include <aether/boot.h>
#include <aether/syscall.h>
#include <aether/tree.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Internal state shared by the source-port adapters. */
int port_error(int error);
int port_status(int status);
int port_io_init(const struct aether_bootstrap *boot);
int64_t port_inherit(aether_handle_t destination, void *context);
void port_close_all(void);
void port_fork_child(void);
char *port_path(const char *path);
struct device_session *port_tree(void);
extern pid_t port_parent, port_pid, port_group;
extern uint64_t port_reaped_ns;
struct port_signals {
    sigset_t ignored, blocked, pending;
    uint64_t timer;
};
void port_signal_save(struct port_signals *state);
void port_signal_restore(const struct port_signals *state);
void port_signal_fork(void);
size_t port_child_count(void);
int port_save_children(aether_handle_t destination, aether_handle_t *out);
int port_restore_children(aether_handle_t startup, size_t offset, size_t count);
int port_wait_children(pid_t pid);
uint64_t port_deadline(uint64_t deadline);
int port_timer_check(void);
