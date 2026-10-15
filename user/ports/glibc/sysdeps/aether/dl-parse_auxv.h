/* Reading the auxiliary vector the kernel left on the stack.

   Two callers share this: the loader, which walks the stack before anything has
   been relocated, and `dl-support.c`, which reads the same vector for a program
   that was linked statically and so has no loader. The Linux port keeps the two
   readers and this one file for that reason.

   What the kernel here writes into the vector is in `sys/libsys/stack.c`, and
   it is the ELF loader's minimum: `AT_PHDR`, `AT_PHENT`, `AT_PHNUM`,
   `AT_PAGESZ`, `AT_BASE`, `AT_ENTRY`, the four ids, `AT_HWCAP`, `AT_SECURE`,
   `AT_RANDOM`, `AT_EXECFN` and the port's own bootstrap pointer. Linux's
   `AT_SYSINFO`, `AT_CLKTCK` and `AT_PLATFORM` are not among them, so the fields
   below that come from those keep the value set here -- which is why the
   `AT_FPUCW` default is the machine's own control word rather than zero. */

#ifndef _DL_PARSE_AUXV_H
#define _DL_PARSE_AUXV_H 1

#include <elf.h>
#include <entry.h>
#include <fpu_control.h>
#include <ldsodefs.h>
#include <link.h>
#include <rseq-internal.h>
#include <unistd.h> /* For __libc_enable_secure.  */

typedef ElfW(Addr) dl_parse_auxv_t[AT_MINSIGSTKSZ + 1];

/* Copy the auxiliary vector into AUXV_VALUES and set up GLRO
   variables.  */
static inline void _dl_parse_auxv(ElfW(auxv_t) * av,
                                  dl_parse_auxv_t auxv_values) {
    auxv_values[AT_ENTRY] = (ElfW(Addr))ENTRY_POINT;
    auxv_values[AT_PAGESZ] = EXEC_PAGESIZE;
    auxv_values[AT_FPUCW] = _FPU_DEFAULT;

    /* NB: Default to a constant CONSTANT_MINSIGSTKSZ.  */
    _Static_assert(__builtin_constant_p(CONSTANT_MINSIGSTKSZ),
                   "CONSTANT_MINSIGSTKSZ is constant");
    auxv_values[AT_MINSIGSTKSZ] = CONSTANT_MINSIGSTKSZ;

    for (; av->a_type != AT_NULL; av++)
        if (av->a_type <= AT_MINSIGSTKSZ)
            auxv_values[av->a_type] = av->a_un.a_val;

    GLRO(dl_pagesize) = auxv_values[AT_PAGESZ];
    __libc_enable_secure = auxv_values[AT_SECURE];
    GLRO(dl_platform) = (void *)auxv_values[AT_PLATFORM];
    GLRO(dl_hwcap) = auxv_values[AT_HWCAP];
    GLRO(dl_hwcap2) = auxv_values[AT_HWCAP2];
    GLRO(dl_hwcap3) = auxv_values[AT_HWCAP3];
    GLRO(dl_hwcap4) = auxv_values[AT_HWCAP4];
    GLRO(dl_clktck) = auxv_values[AT_CLKTCK];
    GLRO(dl_fpu_control) = auxv_values[AT_FPUCW];
    _dl_random = (void *)auxv_values[AT_RANDOM];
    GLRO(dl_minsigstacksize) = auxv_values[AT_MINSIGSTKSZ];

    /* Get the rseq feature size, with a minimum of RSEQ_AREA_SIZE_INITIAL_USED
       (20) for kernels that don't have AT_RSEQ_FEATURE_SIZE.  */
    _rseq_size =
        MAX(auxv_values[AT_RSEQ_FEATURE_SIZE], RSEQ_AREA_SIZE_INITIAL_USED);
    _rseq_align = MAX(auxv_values[AT_RSEQ_ALIGN], RSEQ_MIN_ALIGN);

    DL_PLATFORM_AUXV
}

#endif /* dl-parse_auxv.h */
