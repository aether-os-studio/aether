# Shared toolchain selection for the xbstrap build steps.
#

if [ "$#" -ne 1 ]; then
    echo "toolchain.sh: expected exactly one argument (the target architecture)" >&2
    return 1 2>/dev/null || exit 1
fi

AETHER_ARCH="$1"

case "$AETHER_ARCH" in
riscv32)
    AETHER_TRIPLE=riscv32-unknown-linux-gnu
    AETHER_BARE_TRIPLE=riscv32-none-elf
    AETHER_BARE_CFLAGS="-march=rv32gc -mabi=ilp32d -mcmodel=medany -msmall-data-limit=0 -mno-relax"
    AETHER_SYSTEM_CFLAGS="-march=rv32gc -mabi=ilp32d -mcmodel=medany"
    # RV32 has no lock-free 64-bit atomics, and ilp32's `size_t` is narrower
    # than the ABI's widths; both are the target's shape, not a mistake here.
    AETHER_BARE_CFLAGS="$AETHER_BARE_CFLAGS -Wno-atomic-alignment -Wno-shorten-64-to-32"
    ;;
riscv64)
    AETHER_TRIPLE=riscv64-unknown-linux-gnu
    AETHER_BARE_TRIPLE=riscv64-none-elf
    AETHER_BARE_CFLAGS="-march=rv64gc -mabi=lp64d -mcmodel=medany -msmall-data-limit=0 -mno-relax"
    AETHER_SYSTEM_CFLAGS="-march=rv64gc -mabi=lp64d -mcmodel=medany"
    ;;
aarch64)
    AETHER_TRIPLE=aarch64-unknown-linux-gnu
    AETHER_BARE_TRIPLE=aarch64-none-elf
    # Outlined atomics need libgcc's helpers, which bare components lack.
    AETHER_BARE_CFLAGS="-mno-outline-atomics"
    AETHER_SYSTEM_CFLAGS=""
    ;;
x86_64)
    AETHER_TRIPLE=x86_64-unknown-linux-gnu
    AETHER_BARE_TRIPLE=x86_64-none-elf
    AETHER_BARE_CFLAGS="-mno-red-zone -fPIC"
    AETHER_SYSTEM_CFLAGS="-mno-red-zone"
    ;;
*)
    echo "toolchain.sh: unsupported architecture '$AETHER_ARCH'" >&2
    return 1 2>/dev/null || exit 1
    ;;
esac

# Allow the environment to pin every program, which is what a distribution
# build or a bootstrapping toolchain does.
AETHER_CC="${AETHER_CC:-clang}"
AETHER_CXX="${AETHER_CXX:-clang++}"
AETHER_AR="${AETHER_AR:-llvm-ar}"
AETHER_LD="${AETHER_LD:-ld.lld}"
AETHER_OBJCOPY="${AETHER_OBJCOPY:-llvm-objcopy}"
AETHER_STRIP="${AETHER_STRIP:-llvm-strip}"
AETHER_OBJDUMP="${AETHER_OBJDUMP:-llvm-objdump}"
AETHER_BUILD_JOBS="${AETHER_BUILD_JOBS:-$(nproc 2>/dev/null || echo 4)}"

for program in "$AETHER_CC" "$AETHER_CXX" "$AETHER_AR" "$AETHER_LD" \
    "$AETHER_OBJCOPY" "$AETHER_STRIP"; do
    if ! command -v "$program" >/dev/null 2>&1; then
        echo "toolchain.sh: '$program' was not found in PATH" >&2
        return 1 2>/dev/null || exit 1
    fi
done

# Programs are linked with clang and LLD, but they still need the target's
# low-level helpers: 64-bit division on some cores, stack unwinding, and the
if [ -z "${AETHER_BUILTINS:-}" ]; then
    cross_gcc="${AETHER_TRIPLE}-gcc"
    if command -v "$cross_gcc" >/dev/null 2>&1; then
        AETHER_BUILTINS="$("$cross_gcc" -print-libgcc-file-name 2>/dev/null || true)"
    fi
fi

# Host runtime libraries are usable only when host and target architectures match.
if [ -z "${AETHER_BUILTINS:-}" ] && [ "$AETHER_ARCH" = "$(uname -m)" ]; then
    if command -v gcc >/dev/null 2>&1; then
        host_libgcc="$(gcc -print-libgcc-file-name 2>/dev/null || true)"
        if [ -n "$host_libgcc" ] && [ -f "$host_libgcc" ] &&
            [ -f "$(dirname "$host_libgcc")/crtbeginS.o" ]; then
            AETHER_BUILTINS="$host_libgcc"
        fi
    fi
fi
if [ -z "${AETHER_BUILTINS:-}" ] || [ ! -f "$AETHER_BUILTINS" ]; then
    AETHER_BUILTINS="$("$AETHER_CC" -rtlib=compiler-rt --print-libgcc-file-name \
        --target="$AETHER_TRIPLE" 2>/dev/null || true)"
fi
if [ -n "${AETHER_BUILTINS:-}" ] && [ -f "$AETHER_BUILTINS" ]; then
    AETHER_CRT_DIR="$(dirname "$AETHER_BUILTINS")"
else
    # The freestanding components do not need it; only the libc ports do, and
    # they call aether_require_builtins() for a precise diagnostic.
    AETHER_BUILTINS=""
    AETHER_CRT_DIR=""
fi

# The libraries a program linked against this C library needs, in the order a
# linker wants them: the C library, then the target's builtins.
if [ -n "${AETHER_SYSROOT:-}" ]; then
    AETHER_LINK_LIBS="-L$AETHER_SYSROOT/usr/lib -lc -L$AETHER_CRT_DIR -lgcc"
    export AETHER_LINK_LIBS
fi

aether_require_builtins() {
    if [ -z "$AETHER_BUILTINS" ]; then
        echo "toolchain.sh: no builtins archive for $AETHER_TRIPLE" >&2
        echo "  install a ${AETHER_TRIPLE} cross compiler, or set" >&2
        echo "  AETHER_BUILTINS=/path/to/libgcc.a" >&2
        return 1
    fi
    if [ ! -f "$AETHER_CRT_DIR/crtbeginS.o" ]; then
        echo "toolchain.sh: $AETHER_CRT_DIR has no crtbeginS.o" >&2
        echo "  dynamic links need the C runtime objects that ship with libgcc;" >&2
        echo "  point AETHER_BUILTINS at a cross GCC's libgcc.a" >&2
        return 1
    fi
    return 0
}

export AETHER_ARCH AETHER_TRIPLE AETHER_BARE_TRIPLE AETHER_BUILTINS
export AETHER_CRT_DIR AETHER_LINK_LIBS AETHER_BARE_CFLAGS AETHER_SYSTEM_CFLAGS
export AETHER_CC AETHER_CXX AETHER_AR AETHER_LD AETHER_OBJCOPY AETHER_STRIP
export AETHER_OBJDUMP AETHER_BUILD_JOBS
