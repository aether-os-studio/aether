#ifndef POSIX_LOADER_H
#define POSIX_LOADER_H

#include "credential.h"
#include "state.h"
#include <aether/process.h>

#define POSIX_LOADER_FILES 2U

struct posix_loader {
    const struct posix_process *process;
    size_t count;
    struct {
        aether_handle_t memory;
        uintptr_t mapping;
        size_t size;
        const struct posix_volume *volume;
    } files[POSIX_LOADER_FILES];
};

/* Where a program this server starts comes from. */
int posix_loader_init(uint32_t page_size);

/* Start a load for `process`, whose working directory decides what a relative
 * path means. Call this once per attempt, before asking for the program. */
int posix_loader_source(const struct posix_process *process,
                        struct posix_loader *loader,
                        struct aether_image_source *source);
void posix_loader_release(struct posix_loader *loader);

/* The first `room` bytes of a file that is about to be run, resolved and
 * checked exactly as `posix_loader_source`'s open resolves and checks the file
 * it hands over. */
int posix_loader_head(const struct posix_process *process, const char *path,
                      uint8_t *bytes, size_t room, size_t *length);

/* What the file at `path` asks of the identity of whoever runs it -- see
 * `struct posix_setid`, which is what this fills in. */
int posix_loader_setid(const struct posix_process *process, const char *path,
                       struct posix_setid *asked);

#endif
