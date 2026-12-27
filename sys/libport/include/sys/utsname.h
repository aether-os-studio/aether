#pragma once
struct utsname {
    char sysname[sizeof("Aether")];
    char nodename[sizeof("aether")];
    char release[sizeof("4294967295")];
    char version[sizeof("ABI 4294967295")];
    char machine[sizeof("riscv64")];
};
int uname(struct utsname *);
