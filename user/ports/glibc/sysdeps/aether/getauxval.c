/* `getauxval`, with an answer for a vector that is not there yet.

   Upstream walks `GLRO(dl_auxv)` unconditionally, which is sound because the
   loader has long since parsed the initial stack into it by the time any
   program can ask. This port asks earlier: `__aether_connect` reads its
   bootstrap record -- the posix server's channel -- out of the vector, and a
   *write* reaches `__aether_connect`, because on this system a write is an IPC
   request. The loader reports why it cannot start by writing to its stderr, so
   the first thing that ever asks is the loader's own message path, before
   `_dl_sysdep_start` has walked the stack. The vector is null then, and
   upstream's walk dereferences it.

   A vector that is not there is a missing entry, not a fault: the caller is
   told the value is not available, which is what it is told about every entry
   the vector does not carry either. */

#include <errno.h>
#include <ldsodefs.h>
#include <stdbool.h>
#include <sys/auxv.h>

bool __getauxval2(unsigned long int type, unsigned long int *result) {
    if (type == AT_HWCAP) {
        *result = GLRO(dl_hwcap);
        return true;
    } else if (type == AT_HWCAP2) {
        *result = GLRO(dl_hwcap2);
        return true;
    }

#ifdef HAVE_AUX_VECTOR
    for (ElfW(auxv_t) *p = GLRO(dl_auxv); p != NULL && p->a_type != AT_NULL;
         p++)
        if (p->a_type == type) {
            *result = p->a_un.a_val;
            return true;
        }
#endif

    return false;
}
libc_hidden_def(__getauxval2)

    unsigned long int __getauxval(unsigned long int type) {
    unsigned long int result;

    if (__getauxval2(type, &result))
        return result;

    __set_errno(ENOENT);
    return 0;
}

weak_alias(__getauxval, getauxval) libc_hidden_def(__getauxval)
