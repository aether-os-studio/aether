# Shared toolchain selection for the xbstrap build steps.
#

if [ -z "${AETHER_ARCH:-}" ] && [ "$#" -ne 1 ]; then
    echo "toolchain.sh: expected exactly one argument (the target architecture)" >&2
    return 1 2>/dev/null || exit 1
fi

# When this file is sourced, dash keeps the caller's positional parameters
# instead of applying the arguments passed to the dot command. The build
# scripts already provide AETHER_ARCH in the environment, so prefer it and
# retain the positional argument for direct execution and shells that do pass
# dot arguments correctly.
AETHER_ARCH="${AETHER_ARCH:-${1:-}}"

if [ -z "$AETHER_ARCH" ]; then
    echo "toolchain.sh: expected a target architecture" >&2
    return 1 2>/dev/null || exit 1
fi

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
export AETHER_ARCH AETHER_TRIPLE AETHER_BARE_TRIPLE AETHER_BUILTINS
export AETHER_BARE_CFLAGS AETHER_SYSTEM_CFLAGS
export AETHER_CC AETHER_CXX AETHER_AR AETHER_LD AETHER_OBJCOPY AETHER_STRIP
export AETHER_OBJDUMP AETHER_BUILD_JOBS

# Eager RELA relocation with SysV symbol hashes, understood by libsys.
AETHER_PIE_FLAGS="-nostdlib -pie --no-dynamic-linker --hash-style=sysv -z now -z relro --gc-sections --build-id=none -z max-page-size=4096"
export AETHER_PIE_FLAGS

# Bounded parallel compilation. Reap every process even when one job fails.
pool_pids=""
pool_count=0

pool_add() {
	"$@" &
	pool_pids="$pool_pids $!"
	pool_count=$((pool_count + 1))
	if [ "$pool_count" -ge "$AETHER_BUILD_JOBS" ]; then
		pool_drain
	fi
}

pool_drain() {
	failed=0
	for pid in $pool_pids; do
		if ! wait "$pid"; then
			failed=1
		fi
	done
	pool_pids=""
	pool_count=0
	return "$failed"
}
