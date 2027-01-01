#!/bin/sh
# Clang drops the empty value in Meson's -Wl,-rpath, and the linker then
# treats the next input file as the path. Omit the empty rpath.
compiler=$1
shift
for arg do
    shift
    case "$arg" in
        -Wl,-rpath,) ;;
        *) set -- "$@" "$arg" ;;
    esac
done
exec "$compiler" "$@"
