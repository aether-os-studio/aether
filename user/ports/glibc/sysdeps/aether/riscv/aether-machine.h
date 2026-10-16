#ifndef AETHER_LIBC_MACHINE_H
#define AETHER_LIBC_MACHINE_H

#if __WORDSIZE == 64
#define AETHER_UNAME_MACHINE "riscv64"
#else
#define AETHER_UNAME_MACHINE "riscv32"
#endif
#define AETHER_LINUX_SA_RESTORER 0

#endif
