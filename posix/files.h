#ifndef POSIX_FILES_H
#define POSIX_FILES_H

#include "state.h"
#include <aether/boot.h>

void posix_files_release_window(struct posix_request *request);

/* The bytes of a plain file at `position`, into `bytes`: the volume branch and
 * the filesystem branch of a read, which the pager asks for directly as well.
 */
int posix_file_bytes(struct posix_description *description, uint64_t position,
                     aether_handle_t memory, uint64_t memory_offset,
                     size_t count, size_t *actual);

void posix_files_init(const struct aether_archive *archive,
                      const struct aether_bootstrap *bootstrap,
                      uint32_t page_size);
int posix_resolve(const struct posix_process *process, const char *path,
                  bool follow, struct aether_archive_entry *entry,
                  char canonical[AETHER_POSIX_PATH_MAX]);
/* The path a descriptor was opened by, when the file it names has one. */
int posix_files_descriptor_path(const struct posix_process *process,
                                uint32_t descriptor, char *path,
                                size_t capacity);
/* Whether a call on this descriptor would return now, when the descriptor is
 * one of the devices the server answers itself. */
bool posix_files_device_ready(struct posix_process *process,
                              uint64_t descriptor, uint32_t direction,
                              int *ready, int *hangup);
/* The number a descriptor carries when what it stands for changes, which is
 * what a program watching the mount table waits on. */
int posix_files_stamp(struct posix_process *process,
                      struct aether_posix_control *control);
int posix_file_request(struct posix_process *process,
                       struct aether_posix_control *control,
                       aether_handle_t memory,
                       const struct aether_completion *completion);
/* Whether a request is one the filesystem cannot be asked about -- a read of a
 * device or of a memory object this server holds -- and so one that neither
 * takes the client every file request shares nor is deferred behind a request
 * that has. */
bool posix_file_request_is_local(struct posix_process *process,
                                 struct aether_posix_control *control);
/* Requests sharing an inode preserve their positions and append sequences. */
uint64_t posix_file_request_order(struct posix_process *process,
                                  const struct aether_posix_control *control);
/* The device read by this request, or zero for other operations. */
uint64_t posix_file_request_device(struct posix_process *process,
                                   struct aether_posix_control *control);

#endif
