/* GCC target settings for Aether on x86-64. */

#undef TARGET_OS_CPP_BUILTINS
#define TARGET_OS_CPP_BUILTINS()                                               \
    do {                                                                       \
        builtin_define("__aether__");                                          \
        builtin_define_std("unix");                                            \
        builtin_assert("system=aether");                                       \
        builtin_assert("system=unix");                                         \
    } while (0)

#undef STARTFILE_SPEC
#define STARTFILE_SPEC                                                         \
    "%{!shared:port-start.o%s aether-entry.o%s} crtbeginS.o%s"

#undef ENDFILE_SPEC
#define ENDFILE_SPEC "crtendS.o%s"

#undef LIB_SPEC
#define LIB_SPEC                                                               \
    "-l:libport.so.1 -l:libm.so.1 -l:libdevice.so.1 -l:libnative.so.1 "        \
    "-l:libsys.so.1"

#undef LINK_SPEC
#define LINK_SPEC                                                              \
    "-m elf_x86_64 %{shared:-shared} %{!shared:%{!r:--no-dynamic-linker}} "    \
    "--hash-style=sysv -z noexecstack -z now -z relro -z max-page-size=4096"

#define AETHER_GCC_TARGET 1

#undef DRIVER_SELF_SPECS
#define DRIVER_SELF_SPECS                                                      \
    "%{!mred-zone:-mno-red-zone} "                                             \
    "%{!mdirect-extern-access:-mno-direct-extern-access}"

#undef TARGET_HAVE_TLS
#define TARGET_HAVE_TLS false

#undef TARGET_EMUTLS_REGISTER_COMMON
#define TARGET_EMUTLS_REGISTER_COMMON NULL

#undef LINK_GCC_C_SEQUENCE_SPEC
#define LINK_GCC_C_SEQUENCE_SPEC "%{!nolibc:%L} %G %{!nolibc:%L}"
