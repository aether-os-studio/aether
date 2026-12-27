#!/bin/sh
# Apply the architecture port to a private copy of the SDK's Linux tree.
set -eu
linux=$1
overlay=$2
tree=$3
rebase=$(dirname "$0")/linux-7.3.patch
mkdir -p "$tree"
cp -a --reflink=auto "$linux/." "$tree/"
awk '
    /^diff --git / {
        keep = ($3 ~ /^a\/(arch\/lkl\/|tools\/lkl\/)/ ||
                $3 ~ /^a\/(arch\/Kconfig|drivers\/pci\/(Kconfig|pci.c)|init\/Kconfig|kernel\/(cpu|fork|signal).c|mm\/mm_init.c|scripts\/link-vmlinux.sh)$/ ||
                $3 ~ /^a\/include\/linux\/(cpu|sched|sched\/task_stack|syscalls).h$/)
    }
    keep
' "$overlay" | patch --batch -d "$tree" -p1
patch --batch -d "$tree" -p1 < "$rebase"
