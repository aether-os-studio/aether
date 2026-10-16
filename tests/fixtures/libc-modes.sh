#!/bin/sh
# The checks that are a mode of one program, in one boot: the program is here
# twice, built both ways, and each mode is asked of the build it came from.
set -e

/tests/libc-static.elf signal-workers-check
/tests/libc-shared.elf file-times-check
/tests/libc-static.elf clone-check
/tests/libc-shared.elf clone-check
/tests/libc-shared.elf paged-fork-check

echo "libc-modes: every libc mode passed"
