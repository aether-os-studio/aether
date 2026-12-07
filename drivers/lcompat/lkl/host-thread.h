#ifndef LCOMPAT_HOST_THREAD_H
#define LCOMPAT_HOST_THREAD_H

#include <lkl/asm/host_ops.h>

struct aether_bootstrap;
void aether_lkl_thread_init(const struct aether_bootstrap *boot);
lkl_thread_t aether_lkl_thread_create(void (*fn)(void *), void *arg);
void aether_lkl_thread_detach(void);
void aether_lkl_thread_exit(void);
int aether_lkl_thread_join(lkl_thread_t thread);
lkl_thread_t aether_lkl_thread_self(void);
int aether_lkl_thread_equal(lkl_thread_t first, lkl_thread_t second);
void *aether_lkl_thread_context(void);
void aether_lkl_thread_set_context(void *context);
void *aether_lkl_thread_stack(lkl_ulong_t *size);
struct lkl_tls_key *aether_lkl_tls_alloc(void (*destructor)(void *));
void aether_lkl_tls_free(struct lkl_tls_key *key);
int aether_lkl_tls_set(struct lkl_tls_key *key, void *value);
void *aether_lkl_tls_get(struct lkl_tls_key *key);

#endif
