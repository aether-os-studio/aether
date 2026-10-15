/* The dynamic linker's start-up, and the stack it is handed.

   The walk below is the ELF psABI's rather than a kernel's: argc, argv and the
   environment on the stack the loader is entered with, then a null, then the
   auxiliary vector. The vector itself is read by `_dl_parse_auxv`, which the
   static start-up reads it with as well; what is left here is the walk up to
   it and the call into `dl_main`.

   There is no break. `brk` and `sbrk` are the generic stubs here and fail, so
   the calls the Linux version makes to move the break out from under
   `dl-minimal`'s allocator are not made: the heap on this system is a memory
   object mapped on demand, not an extent that grows. */

#include <_itoa.h>
#include <assert.h>
#include <elf.h>
#include <errno.h>
#include <ldsodefs.h>
#include <libc-internal.h>
#include <string.h>
#include <unistd.h>

#include <dl-auxv.h>
#include <dl-hwcap-check.h>
/* This is what defines `DL_PLATFORM_INIT`, which the start-up below calls and
   nothing else in this file names: without it the call is not made and nothing
   says so, because the call is behind `#ifdef` -- as it is upstream, where the
   line is only ever reached because this header is included first. */
#include <dl-machine.h>
#include <dl-parse_auxv.h>
#include <dl-tunables.h>

/* The processor's tunable callbacks.
 *
 * `cpu-features.c` reaches for `_dl_tunable_set_hwcaps` by name --
 * `TUNABLE_CALLBACK (set_hwcaps)` -- and the definition is not a file of its
 * own and never was: it is `sysdeps/x86/cpu-tunables.c`, textually included
 * here. Linux writes that line in `sysdeps/unix/sysv/linux/x86/dl-sysdep.c`
 * and the Hurd in `sysdeps/mach/hurd/x86/dl-sysdep.c`, each in front of its own
 * operating system's file, and a port whose chain reads neither ends up with
 * the call and no callee.
 *
 * It is outside the `SHARED` guard below because the call is: `cpu-features.c`
 * is compiled into the static library too, and what a machine's `glibc.cpu.*`
 * tunables say about its instruction set is not a question about dynamic
 * linking. */
#include <sysdeps/x86/cpu-tunables.c>

#ifdef SHARED

extern char **_environ attribute_hidden;

/* Protect SUID program against misuse of file descriptors.  */
extern void __libc_check_standard_fds(void);

int __libc_enable_secure attribute_relro = 0;
rtld_hidden_data_def(__libc_enable_secure)
    /* This variable contains the lowest stack address ever used.  */
    void *__libc_stack_end attribute_relro = NULL;
rtld_hidden_data_def(__libc_stack_end) void *_dl_random attribute_relro = NULL;

/* Arguments passed to dl_main.  */
struct dl_main_arguments {
    const ElfW(Phdr) * phdr;
    ElfW(Word) phnum;
    ElfW(Addr) user_entry;
};

/* Separate function, so that dl_main can be called without the large
   array on the stack.  */
static void _dl_sysdep_parse_arguments(void **start_argptr,
                                       struct dl_main_arguments *args) {
    _dl_argc = (intptr_t)*start_argptr;
    _dl_argv = (char **)(start_argptr + 1); /* Necessary aliasing violation.  */
    _environ = _dl_argv + _dl_argc + 1;
    for (char **tmp = _environ;; ++tmp)
        if (*tmp == NULL) {
            /* Another necessary aliasing violation.  */
            GLRO(dl_auxv) = (ElfW(auxv_t) *)(tmp + 1);
            break;
        }

    dl_parse_auxv_t auxv_values = {
        0,
    };
    _dl_parse_auxv(GLRO(dl_auxv), auxv_values);

    args->phdr = (const ElfW(Phdr) *)auxv_values[AT_PHDR];
    args->phnum = auxv_values[AT_PHNUM];
    args->user_entry = auxv_values[AT_ENTRY];
}

ElfW(Addr)
    _dl_sysdep_start(void **start_argptr,
                     void (*dl_main)(const ElfW(Phdr) * phdr, ElfW(Word) phnum,
                                     ElfW(Addr) * user_entry,
                                     ElfW(auxv_t) * auxv)) {
    __libc_stack_end = (void *)start_argptr;

    struct dl_main_arguments dl_main_args;
    _dl_sysdep_parse_arguments(start_argptr, &dl_main_args);

    dl_hwcap_check();

    __tunables_init(_environ, (char **)(start_argptr + 1));

    /* Initialize DSO sorting algorithm after tunables.  */
    _dl_sort_maps_init();

    /* The machine's own initialization, and on this processor it is not
       optional. `sysdeps/x86_64/dl-machine.h` defines this as
       `dl_platform_init()`, whose loader half calls `_dl_x86_init_cpu_features`
       -- and for a dynamically linked program *that* is the only thing that
       ever collects the CPUID bits into `_dl_x86_cpu_features`. A static
       program gets them from `__libc_start_main` instead, which is why the
       gap showed only here: with the structure left at zero,
       `get_isa_level` finds no baseline -- it starts from zero and sets
       `GNU_PROPERTY_X86_ISA_1_BASELINE` only if SSE2 and its neighbours are
       marked usable -- and the loader then refuses every library on the
       ground that "CPU ISA level is lower than required". */
#ifdef DL_PLATFORM_INIT
    DL_PLATFORM_INIT;
#endif

    /* If this is a SUID program we make sure that FDs 0, 1, and 2 are
       allocated.  If necessary we are doing it ourself.  If it is not
       possible we stop the program.  */
    if (__builtin_expect(__libc_enable_secure, 0))
        __libc_check_standard_fds();

    (*dl_main)(dl_main_args.phdr, dl_main_args.phnum, &dl_main_args.user_entry,
               GLRO(dl_auxv));
    return dl_main_args.user_entry;
}

void _dl_sysdep_start_cleanup(void) {}

void _dl_show_auxv(void) {
    char buf[64];
    ElfW(auxv_t) * av;

    /* Terminate string.  */
    buf[63] = '\0';

    for (av = GLRO(dl_auxv); av->a_type != AT_NULL; ++av) {
        static const struct {
            const char label[22];
            enum { unknown = 0, dec, hex, str, ignore } form : 8;
        } auxvars[] = {
            [AT_EXECFD - 2] = {"EXECFD:            ", dec},
            [AT_EXECFN - 2] = {"EXECFN:            ", str},
            [AT_PHDR - 2] = {"PHDR:              0x", hex},
            [AT_PHENT - 2] = {"PHENT:             ", dec},
            [AT_PHNUM - 2] = {"PHNUM:             ", dec},
            [AT_PAGESZ - 2] = {"PAGESZ:            ", dec},
            [AT_BASE - 2] = {"BASE:              0x", hex},
            [AT_FLAGS - 2] = {"FLAGS:             0x", hex},
            [AT_ENTRY - 2] = {"ENTRY:             0x", hex},
            [AT_NOTELF - 2] = {"NOTELF:            ", hex},
            [AT_UID - 2] = {"UID:               ", dec},
            [AT_EUID - 2] = {"EUID:              ", dec},
            [AT_GID - 2] = {"GID:               ", dec},
            [AT_EGID - 2] = {"EGID:              ", dec},
            [AT_PLATFORM - 2] = {"PLATFORM:          ", str},
            [AT_HWCAP - 2] = {"HWCAP:             0x", hex},
            [AT_HWCAP2 - 2] = {"HWCAP2:            0x", hex},
            [AT_HWCAP3 - 2] = {"HWCAP3:            0x", hex},
            [AT_HWCAP4 - 2] = {"HWCAP4:            0x", hex},
            [AT_CLKTCK - 2] = {"CLKTCK:            ", dec},
            [AT_FPUCW - 2] = {"FPUCW:             ", hex},
            [AT_DCACHEBSIZE - 2] = {"DCACHEBSIZE:       0x", hex},
            [AT_ICACHEBSIZE - 2] = {"ICACHEBSIZE:       0x", hex},
            [AT_UCACHEBSIZE - 2] = {"UCACHEBSIZE:       0x", hex},
            [AT_IGNOREPPC - 2] = {"IGNOREPPC", ignore},
            [AT_SECURE - 2] = {"SECURE:            ", dec},
            [AT_BASE_PLATFORM - 2] = {"BASE_PLATFORM:     ", str},
            [AT_SYSINFO - 2] = {"SYSINFO:           0x", hex},
            [AT_SYSINFO_EHDR - 2] = {"SYSINFO_EHDR:      0x", hex},
            [AT_RANDOM - 2] = {"RANDOM:            0x", hex},
            [AT_RSEQ_FEATURE_SIZE - 2] = {"RSEQ_FEATURE_SIZE: ", dec},
            [AT_RSEQ_ALIGN - 2] = {"RSEQ_ALIGN:        ", dec},
            [AT_MINSIGSTKSZ - 2] = {"MINSIGSTKSZ:       ", dec},
        };
        unsigned int idx = (unsigned int)(av->a_type - 2);

        if ((unsigned int)av->a_type < 2u ||
            (idx < sizeof(auxvars) / sizeof(auxvars[0]) &&
             auxvars[idx].form == ignore))
            continue;

        assert(AT_NULL == 0);
        assert(AT_IGNORE == 1);

        if (idx < sizeof(auxvars) / sizeof(auxvars[0]) &&
            auxvars[idx].form != unknown) {
            const char *val = (char *)av->a_un.a_val;

            if (__builtin_expect(auxvars[idx].form, dec) == dec)
                val = _itoa((unsigned long int)av->a_un.a_val,
                            buf + sizeof buf - 1, 10, 0);
            else if (__builtin_expect(auxvars[idx].form, hex) == hex)
                val = _itoa((unsigned long int)av->a_un.a_val,
                            buf + sizeof buf - 1, 16, 0);

            _dl_printf("AT_%s%s\n", auxvars[idx].label, val);

            continue;
        }

        /* Unknown value: print a generic line.  */
        char buf2[17];
        buf2[sizeof(buf2) - 1] = '\0';
        const char *val2 = _itoa((unsigned long int)av->a_un.a_val,
                                 buf2 + sizeof buf2 - 1, 16, 0);
        const char *val =
            _itoa((unsigned long int)av->a_type, buf + sizeof buf - 1, 16, 0);
        _dl_printf("AT_??? (0x%s): 0x%s\n", val, val2);
    }
}

#endif /* SHARED */
