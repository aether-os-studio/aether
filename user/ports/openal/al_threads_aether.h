#include <aether/lock.h>
#include <aether/ipc.h>
#include <aether/syscall.h>
#include "media-thread.h"

typedef struct media_thread *althrd_t;
typedef struct {
    struct ulock lock;
    _Atomic uintptr_t owner;
    size_t depth;
    bool recursive;
} almtx_t;
typedef atomic_uint alcnd_t;
typedef atomic_uint alsem_t;
typedef atomic_uint alonce_flag;
typedef struct altss_key *altss_t;
#define AL_ONCE_FLAG_INIT 0

int almtx_lock(almtx_t *mutex);
int almtx_trylock(almtx_t *mutex);
int almtx_unlock(almtx_t *mutex);
void *altss_get(altss_t key);
int altss_set(altss_t key, void *value);
void alcall_once(alonce_flag *once, void (*callback)(void));
static inline void althrd_yield(void) { (void)aether_yield(); }
static inline void althrd_deinit(void) {}
static inline void althrd_thread_detach(void) {}
