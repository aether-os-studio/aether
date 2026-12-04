#!/bin/sh
# Update xbstrap packages while holding the shared source and build locks.

set -eu

python=${1:?expected Python command}
xbstrap=${2:?expected xbstrap command}
source_root=${3:?expected source root}
build_root=${4:?expected build root}
arch=${5:?expected architecture}
native_list=${6:?expected package list path}
repo_root="$(cd "$(dirname "$0")/../.." && pwd)"

cd "$repo_root"
mkdir -p "$source_root/sources"
exec 8>"$source_root/sources/.package-build.lock"
flock 8
exec 9>"$build_root/.package-build.lock"
flock 9

"$python" user/tools/bootstrap-lists.py invalidate "$build_root" "$arch"
"$xbstrap" -S "$source_root" -C "$build_root" install --all
"$python" user/tools/bootstrap-lists.py record "$build_root" "$arch"

temporary="$native_list.tmp"
trap 'rm -f "$temporary"' EXIT
"$xbstrap" -S "$source_root" -C "$build_root" list-pkgs > "$temporary"
if ! cmp -s "$temporary" "$native_list"; then
	cp "$temporary" "$native_list"
fi
