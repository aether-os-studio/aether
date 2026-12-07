#ifndef LCOMPAT_HOST_SYNC_H
#define LCOMPAT_HOST_SYNC_H

#include <lkl/asm/host_ops.h>
#include <stdint.h>

struct lkl_sem *aether_lkl_sem_alloc(int count);
void aether_lkl_sem_free(struct lkl_sem *sem);
void aether_lkl_sem_up(struct lkl_sem *sem);
void aether_lkl_sem_down(struct lkl_sem *sem);
struct lkl_mutex *aether_lkl_mutex_alloc(int recursive);
void aether_lkl_mutex_free(struct lkl_mutex *mutex);
void aether_lkl_mutex_lock(struct lkl_mutex *mutex);
void aether_lkl_mutex_unlock(struct lkl_mutex *mutex);
unsigned long long aether_lkl_time(void);
void aether_lkl_print(const char *text, int length);
void aether_lkl_panic(void);
void *aether_lkl_page_alloc(lkl_ulong_t size);
void aether_lkl_page_free(void *address, lkl_ulong_t size);
uint32_t aether_lkl_protections(enum lkl_prot prot);
void *aether_lkl_mmap(void *address, lkl_ulong_t size, enum lkl_prot prot);
int aether_lkl_munmap(void *address, lkl_ulong_t size);

#endif
