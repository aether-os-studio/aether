#!/bin/sh
# The programs this machine runs with a console and nothing else, in one boot:
# each prints the line the check reads back, and a failed stage stops the rest.
set -e

/tests/statx.elf
/tests/meminfo.elf
/tests/capability.elf
/tests/sched.elf
/tests/pty.elf
/tests/credential.elf
/tests/vt.elf
/tests/blockdev.elf

/bin/bash /link.sh
/bin/bash /timer.sh

echo "libc-console: every console program passed"
