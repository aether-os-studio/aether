/* The loader's lock hooks, non-NULL from the first instruction.

   `elf/dl-writev.h` -- the only place the loader writes a message from --
   takes `GL(dl_load_lock)` through the two pointers below whenever
   `RTLD_PRIVATE_ERRNO` is set and `_dl_starting_up` is zero, and both hold
   for the whole of the loader's own start-up: `RTLD_PRIVATE_ERRNO` is one
   here because this port's `Implies` is Linux's, and `elf/rtld.c` declares
   `_dl_starting_up` *zero*, raising it only at the end of `dl_main`.

   NPTL points them at a dummy in `__tls_pre_init_tp`
   (`sysdeps/nptl/dl-tls_init_tp.c`) before anything can print. This port
   never runs that -- it has no NPTL `__libc_start_main`, and its thread
   pointer is laid down by the server rather than by `init_tls` -- so they
   were eight zero bytes each, and the first `_dl_fatal_printf` of any kind
   died on an instruction fetch at address 0. Every diagnostic the loader
   could have given was a landmine, which is why this one took so long to
   read: the message explaining the failure was itself the failure.

   Initialized here, at definition, because nothing the port owns runs early
   enough otherwise. `__rtld_mutex_init` still hands them to libc's real
   mutexes once it is mapped, so only start-up is answered by the dummy. */

#include <assert.h>
#include <first-versions.h>
#include <ldsodefs.h>

static int rtld_mutex_dummy(pthread_mutex_t *lock) { return 0; }

__typeof(pthread_mutex_lock) *___rtld_mutex_lock attribute_relro =
    rtld_mutex_dummy;
__typeof(pthread_mutex_unlock) *___rtld_mutex_unlock attribute_relro =
    rtld_mutex_dummy;

void __rtld_mutex_init(void) {
    /* There is an implicit assumption here that the lock counters are
       zero and this function is called while nothing is locked.  For
       early initialization of the mutex functions this is true because
       it happens directly in dl_main in elf/rtld.c, and not some ELF
       constructor while holding loader locks.  */

    struct link_map *libc_map = GL(dl_ns)[LM_ID_BASE].libc_map;

    const ElfW(Sym) *sym = _dl_lookup_direct(
        libc_map, "pthread_mutex_lock", 0x4f152227, /* dl_new_hash output.  */
        FIRST_VERSION_libc_pthread_mutex_lock_STRING,
        FIRST_VERSION_libc_pthread_mutex_lock_HASH);
    assert(sym != NULL);
    ___rtld_mutex_lock = DL_SYMBOL_ADDRESS(libc_map, sym);

    sym = _dl_lookup_direct(libc_map, "pthread_mutex_unlock",
                            0x7dd7aaaa, /* dl_new_hash output.  */
                            FIRST_VERSION_libc_pthread_mutex_unlock_STRING,
                            FIRST_VERSION_libc_pthread_mutex_unlock_HASH);
    assert(sym != NULL);
    ___rtld_mutex_unlock = DL_SYMBOL_ADDRESS(libc_map, sym);
}
