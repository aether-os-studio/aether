/* How many processors the machine has, and how many pages.

   The generic `misc/getsysstats.c` has nothing to ask: it answers 1 for both
   processor counts and refuses the page counts with `ENOSYS`, which is what
   `sysconf (_SC_PHYS_PAGES)` was returning -- and a program that multiplies
   that by the page size to find out how much memory the machine has, as
   systemd's `physical_memory` does, asserts on the negative and aborts.

   This port does have something to ask. `AETHER_INFO_BASIC` answers the page
   size, the configured and online processor counts, and -- in the same unit as
   the page size -- how many pages there are and how many are free. It is the
   same call `/proc/meminfo` is built from, so the two cannot disagree. */

#include <errno.h>
#include <sys/sysinfo.h>

#include <aether/info.h>
#include <aether/syscall.h>

/* The machine's own account of itself. Asked once per question rather than
   cached: how many pages are free changes as they are handed out. */
static int machine_info(struct aether_kernel_info *info) {
    int64_t result =
        aether_get_kernel_info(AETHER_INFO_BASIC, 0, info, sizeof(*info));
    if (result != (int64_t)sizeof(*info) ||
        info->abi_version != AETHER_INFO_ABI_VERSION) {
        __set_errno(ENOSYS);
        return -1;
    }
    return 0;
}

int __get_nprocs_conf(void) {
    struct aether_kernel_info info;
    if (machine_info(&info) != 0)
        return 1;
    return (int)info.cpu_count;
}
libc_hidden_def(__get_nprocs_conf)
    weak_alias(__get_nprocs_conf, get_nprocs_conf)

        int __get_nprocs(void) {
    struct aether_kernel_info info;
    if (machine_info(&info) != 0)
        return 1;
    return (int)info.online_cpu_count;
}
libc_hidden_def(__get_nprocs) weak_alias(__get_nprocs, get_nprocs)

    long int __get_phys_pages(void) {
    struct aether_kernel_info info;
    if (machine_info(&info) != 0)
        return -1;
    return (long int)info.total_pages;
}
libc_hidden_def(__get_phys_pages) weak_alias(__get_phys_pages, get_phys_pages)

    long int __get_avphys_pages(void) {
    struct aether_kernel_info info;
    if (machine_info(&info) != 0)
        return -1;
    return (long int)info.available_pages;
}
libc_hidden_def(__get_avphys_pages)
    weak_alias(__get_avphys_pages, get_avphys_pages)
