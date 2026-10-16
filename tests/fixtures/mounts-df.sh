#!/bin/sh
# The mount table and what df makes of it, in one boot: the disk is mounted
# once, read back by a program, and then asked about by df.
set -e

/bin/bash /mounts.sh
/bin/bash /df.sh
