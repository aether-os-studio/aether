#ifndef AETHER_LIBRARY_H
#define AETHER_LIBRARY_H

#include <aether/types.h>
#include <stdbool.h>

struct aether_image_source;
struct aether_library;

#ifdef __cplusplus
extern "C" {
#endif

/* Link an ELF shared object and its dependency group in the calling program.
 * Already-linked startup libraries satisfy dependencies by SONAME. Other
 * dependencies are opened through the same source. The source is borrowed
 * only for this call. Initializers finish before the result is published. */
int aether_library_open(const struct aether_image_source *source,
                        const char *path, struct aether_library **library);

/* Reuse supplied libraries when their SONAMEs match dependencies of the new
 * library. Hold references to the supplied libraries throughout this call.
 * The new library retains only the dependencies it reuses. */
int aether_library_open_scoped(const struct aether_image_source *source,
                               const char *path,
                               struct aether_library *const *scope,
                               size_t count, struct aether_library **library);

/* Open a library from a named filesystem service. Provided by libdevice. */
int aether_tree_library_open(aether_handle_t bus, const char *tree,
                             const char *path, struct aether_library **library);
int aether_tree_library_open_scoped(aether_handle_t bus, const char *tree,
                                    const char *path,
                                    struct aether_library *const *scope,
                                    size_t count,
                                    struct aether_library **library);

/* Look up an export in the library and the dependencies loaded with it. */
void *aether_library_find(const struct aether_library *library,
                          const char *name);

/* Test ownership of a mapped address, excluding borrowed libraries. */
bool aether_library_contains(const struct aether_library *library,
                             const void *address);

/* Register runtime cleanup before publishing a newly opened library.
 * Runs on the final close, including references held by dependencies. */
void aether_library_set_finalizer(
    struct aether_library *library,
    void (*finalize)(const struct aether_library *));

/* Retain a live library while sharing its handle with another owner. */
void aether_library_retain(struct aether_library *library);

/* Discard borrowed symbols before releasing the owner's reference. The
 * final reference runs the finalizers and releases the mappings. */
int aether_library_close(struct aether_library *library);

#ifdef __cplusplus
}
#endif

#endif
