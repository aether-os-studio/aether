#ifndef AETHER_PROCESS_H
#define AETHER_PROCESS_H

#include <aether/archive.h>
#include <aether/thread.h>

struct aether_spawn_options {
    aether_handle_t archive;
    /* Archive backing used for loading, without granting it to the child. */
    aether_handle_t image_memory;
    aether_handle_t endpoint;
    aether_handle_t devices;
    aether_handle_t ddi;
    aether_handle_t management;
    uint32_t endpoint_rights;
    uint32_t reserved;
    uint32_t argument_count;
    uint32_t environment_count;
    uint64_t stack_size;
    /* What the new program is told its initramfs is. */
    uint64_t initramfs_size;
    const char *const *argv;
    const char *const *envp;
    /* Populate a private handle space before the first instruction. Return
     * a child-local handle for bootstrap.startup, or a negative error. */
    int64_t (*inherit)(aether_handle_t handles, void *context);
    void *context;
    struct aether_identity identity;
    uint32_t ddi_rights;
};

/* Reserved option bit: the new program runs with service wake-up priority. */
#define AETHER_SPAWN_SERVICE 1U
#define AETHER_SPAWN_IDENTITY 2U

/* Where a program's bytes come from. */
struct aether_image_source {
    int (*open)(void *context, const char *path, const void **data,
                size_t *size);
    void (*close)(void *context, const void *data);
    void *context;
    /* Optional resident immutable source: borrow full pages, copy boundaries.
     */
    int64_t (*view)(void *context, const void *data, size_t file_size,
                    size_t total, size_t prefix, uint32_t protections);
};

int64_t aether_process_spawn(const struct aether_archive *archive,
                             const char *path,
                             const struct aether_spawn_options *options);
int64_t aether_process_prepare(const struct aether_archive *archive,
                               const char *path,
                               const struct aether_spawn_options *options);
/* Load and link into new spaces, then replace the current image. A failure
 * returns to the original image with its handles and mappings intact. */
int aether_process_replace_source(const struct aether_image_source *source,
                                  const char *path,
                                  const struct aether_spawn_options *options);
int64_t
aether_process_prepare_source(const struct aether_image_source *source,
                              const char *path,
                              const struct aether_spawn_options *options);

#endif
