#ifndef POSIX_FSCLIENT_H
#define POSIX_FSCLIENT_H

#include <aether/archive.h>
#include <aether/ambus.h>
#include <aether/ipc.h>
#include <stdbool.h>
#include <stdint.h>

#include "vfs.h"

struct aether_bootstrap;

/* ext2 numbers its inodes from the root at 2 inside a 32-bit space, so the
 * client keeps the ones it hands out in a segment of its own. */
#define POSIX_FSCLIENT_IDENTIFIER_BASE (UINT64_C(1) << 41)

/* The longest bus name a filesystem service can be asked for by. */
#define POSIX_FSCLIENT_SERVICE_MAX AMBUS_NAME_SIZE
#define POSIX_FSCLIENT_SESSIONS 8U

/* Ask for the filesystem served at `service` -- a bus name such as "fs/0" -- to
 * be mounted at `path`, which is where the program that asked for it said it
 * goes. */
int posix_fsclient_request(aether_handle_t bus, const char *bus_name,
                           const char *path, const char *source,
                           uint32_t device, uint32_t flags);

/* Carry a recorded request forward: keep asking the bus for the service, and
 * mount at the path the request named once it answers. */
int posix_fsclient_start(aether_handle_t bus);

/* Whether the filesystem was reached and mounted. */
bool posix_fsclient_ready(void);
/* Whether a request that reaches the filesystem is frozen: one was mounted and
 * nothing serves it now. */
bool posix_fsclient_frozen(void);
/* Read-only pagers may share backing for the same file at this generation. */
bool posix_fsclient_data_generation(uint64_t *generation);

/* One ordered request sequence per session, with bounded cross-process
 * concurrency. */
int posix_fsclient_begin(uint64_t cookie);
/* The same hold for the one request that is starting a program, which is the
 * one sequence of calls too long to replay. */
int posix_fsclient_begin_serial(uint64_t cookie);
/* Shared file positions and append sequences stay ordered per inode. */
int posix_fsclient_begin_file(uint64_t cookie, uint64_t order, bool serial);
/* Release the client once its request has been answered. */
void posix_fsclient_finish(void);
/* Let go of the client on behalf of a request that will never be run again,
 * because the process that made it went away while it was parked. */
void posix_fsclient_release(uint64_t cookie);
/* Whether another request owns this inode or all usable sessions are busy. */
bool posix_fsclient_owned_by(uint64_t cookie, uint64_t order);
/* Whether a call is out and its answer has not arrived. Until it does there
 * is nothing a waiting request can do but wait again. */
bool posix_fsclient_pending(uint64_t cookie);
/* Whether the client is held for nothing: no call out and nothing collected. */
bool posix_fsclient_idle(uint64_t cookie);
/* Answer a read of a file on the mounted filesystem out of the bytes kept from
 * earlier reads, into `memory` from its start, when the request `cookie` has
 * asked the service nothing yet and every byte of the range is kept. */
bool posix_fsclient_read_cached(uint64_t cookie, uint64_t identifier,
                                uint64_t offset, aether_handle_t memory,
                                size_t length, size_t *actual);
/* Append at most POSIX_FSCLIENT_SESSIONS queues to the caller's wait set. */
size_t posix_fsclient_observe(struct aether_queue_wait *wait);
bool posix_fsclient_poll(void);

extern const struct posix_filesystem posix_fsclient_filesystem;

#endif
