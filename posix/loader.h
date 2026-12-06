#ifndef POSIX_LOADER_H
#define POSIX_LOADER_H

#include "credential.h"
#include "state.h"
#include <aether/process.h>

#define POSIX_LOADER_FILES 2U

struct posix_loader {
    const struct posix_process *process;
    const struct aether_archive_entry *program;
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
                        const struct aether_archive_entry *program,
                        struct posix_loader *loader,
                        struct aether_image_source *source);
void posix_loader_release(struct posix_loader *loader);

int posix_loader_resolve(const struct posix_process *process, const char *path,
                         struct aether_archive_entry *entry, char *canonical);

/* The first `room` bytes of the resolved executable. */
int posix_loader_head(const struct aether_archive_entry *entry, uint8_t *bytes,
                      size_t room, size_t *length);

struct posix_setid posix_loader_setid(const struct aether_archive_entry *entry,
                                      const char *canonical);

#endif
