/* `uname`, answered from what this system calls itself.

   The file exists because the two glibc falls back to call each other
   forever. `posix/uname.c` is written for a system whose only source for a
   system name is `gethostname`, and `sysdeps/posix/gethostname.c` is written
   for one whose `uname` is somewhere else -- each calls the other, which is
   sound only if exactly one of them is reached. Linux never reaches either:
   `sysdeps/unix/sysv/linux` replaces both, which is why upstream has not
   noticed. This port reads neither that directory nor the Hurd's, so both
   fallbacks are what it compiles, and the two calls recurse into each other
   until the stack is gone -- eight megabytes of frames, and the fault that
   ends a boot arrives inside `gethostname`, a long way from the cause.

   What it answers with is the identity the rest of the system already agrees
   on, so that there is one account of it rather than two. The hostname is
   `AETHER_HOSTNAME` from <aether/info.h>, which is the same string the POSIX
   server serves as `/proc/sys/kernel/hostname`; the other three are what
   `/etc/os-release` names -- this system is `Aether`, its release is `0.1`,
   and the human-readable name of the release is what `version` carries. The
   machine is the architecture as Linux names it, because that field is read
   by programs deciding what this machine is rather than what this system is,
   and the answer to that is `x86_64`.

   `gethostname` is left where it is: `sysdeps/posix/gethostname.c` asks
   `uname` and copies a field out, which is the right shape once `uname` is
   answered here rather than by a call back into it. */

#include <errno.h>
#include <string.h>
#include <sys/utsname.h>

#include <aether/info.h>

#include <aether-machine.h>

/* One field, which is a fixed-width array: `strncpy` fills the rest with
   zeroes, which is what a program reading the whole field expects, and a name
   that is too long is truncated rather than refused -- the field cannot hold
   it and `uname` has no error for that. */
static void field(char *destination, size_t capacity, const char *value) {
    strncpy(destination, value, capacity);
}

int __uname(struct utsname *name) {
    if (name == NULL) {
        __set_errno(EINVAL);
        return -1;
    }

    field(name->sysname, sizeof(name->sysname), "Aether");
    field(name->nodename, sizeof(name->nodename), AETHER_HOSTNAME);
    field(name->release, sizeof(name->release), "0.1");
    field(name->version, sizeof(name->version), "Aether OS");
    field(name->machine, sizeof(name->machine), AETHER_UNAME_MACHINE);
    /* Linux fills this one from the NIS domain name and leaves it as this
       when there is none, which is what it is here. The header names the
       field twice -- `domainname` when the caller asked for the GNU
       extensions and `__domainname` otherwise -- and this file is compiled
       without them, so both spellings have to be named. */
#ifdef __USE_GNU
    field(name->domainname, sizeof(name->domainname), "(none)");
#else
    field(name->__domainname, sizeof(name->__domainname), "(none)");
#endif
    return 0;
}
weak_alias(__uname, uname) libc_hidden_def(__uname) libc_hidden_def(uname)
