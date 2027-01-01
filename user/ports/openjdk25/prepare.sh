#!/bin/sh
# Prepare an isolated OpenJDK source tree with the Aether platform sources.
set -eu

if [ "$#" -ne 2 ]; then
    echo "usage: sh $0 <jdk-25.0.5.1-ga.tar.gz> <output-directory>" >&2
    exit 2
fi

recipe=$(cd "$(dirname "$0")" && pwd)
archive=$(realpath "$1")
destination=$(realpath -m "$2")
if [ -e "$destination" ] || [ -L "$destination" ]; then
    echo "OpenJDK source destination already exists: $destination" >&2
    exit 1
fi

expected=b4a28f325bc5f38f87c13489a5825613bba78a0e55ebe4202a993e982c62922e
printf '%s  %s\n' "$expected" "$archive" | sha256sum --check --status

temporary=$(mktemp -d "$(dirname "$destination")/.openjdk-aether.XXXXXXXX")
trap 'rm -rf -- "$temporary"' EXIT
trap 'exit 1' HUP INT TERM
tar -xzf "$archive" -C "$temporary" --strip-components=1
for patch_file in "$recipe/patches/"*.patch; do
    patch --batch --forward -d "$temporary" -p1 -i "$patch_file"
done
cp -R "$recipe/src/." "$temporary/src/"
mv -T -- "$temporary" "$destination"
