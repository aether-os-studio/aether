#!/bin/sh
# The distribution's own binaries against this machine's C library: the shell
# does the work, and one other tool says that it runs too.
set -e

/bin/bash /bash.sh

/usr/bin/sed s/no/yes/ /tests/input
