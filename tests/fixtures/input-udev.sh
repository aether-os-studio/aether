#!/bin/sh
# Two answers about input in one boot: the keyboard stays readable while a
# program is loaded, and udev -- which keeps the boot up -- describes it.
set -e

/tests/inputload.elf --paired

/bin/bash /udev.sh
