#include <misc/makedev.c>
#include <shlib-compat.h>

/* Keep the version previously exported by the port as a compatibility ABI. */
#if SHLIB_COMPAT(libc, GLIBC_2_3_3, GLIBC_2_25)
strong_alias(gnu_dev_major, __aether_dev_major_compat);
strong_alias(gnu_dev_minor, __aether_dev_minor_compat);
strong_alias(gnu_dev_makedev, __aether_dev_makedev_compat);
compat_symbol(libc, __aether_dev_major_compat, gnu_dev_major, GLIBC_2_25);
compat_symbol(libc, __aether_dev_minor_compat, gnu_dev_minor, GLIBC_2_25);
compat_symbol(libc, __aether_dev_makedev_compat, gnu_dev_makedev, GLIBC_2_25);
#endif
