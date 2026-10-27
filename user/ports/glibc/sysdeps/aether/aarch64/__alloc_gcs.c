#include <errno.h>
#include <stddef.h>
#include "aarch64-gcs.h"

/* Aether advertises no GCS in hwcap, so no thread ever asks for one. */
void *__alloc_gcs(size_t stack_size, struct gcs_record *gcs) {
    (void)stack_size;
    (void)gcs;
    __set_errno(ENOSYS);
    return NULL;
}
