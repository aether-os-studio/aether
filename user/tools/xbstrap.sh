#!/bin/sh
# Run the pinned xbstrap with the pinned dependencies.
#

set -eu

version=0.36
tag="${AETHER_XBSTRAP_TAG:-v$version}"
tools_dir="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$tools_dir/../.." && pwd)"
directory="${AETHER_XBSTRAP_DIR:-$root/build/xbstrap}"

# A distribution-provided xbstrap always wins: it is what a package manager
# installs and it is guaranteed to have its dependencies.
if command -v xbstrap >/dev/null 2>&1 && [ -z "${AETHER_XBSTRAP_FORCE_LOCAL:-}" ]; then
    exec xbstrap "$@"
fi

package="$directory/xbstrap-$version"

if [ ! -f "$package/xbstrap/__init__.py" ]; then
    echo "fetching xbstrap $tag into $directory" >&2
    mkdir -p "$directory"
    rm -rf "$directory/checkout"
    # A tag fetch is shallow, which is all a fixed build tool needs.
    git clone --quiet --depth 1 --branch "$tag" \
        https://github.com/managarm/xbstrap.git "$directory/checkout"
    rm -rf "$package"
    mkdir -p "$package"
    cp -R "$directory/checkout/xbstrap" "$package/xbstrap"
    rm -rf "$directory/checkout"
    # Running from a source tree skips installation, so the metadata that
    # importlib.metadata reads has to be supplied by hand.
    metadata="$package/xbstrap-$version.dist-info"
    mkdir -p "$metadata"
    cat >"$metadata/METADATA" <<EOF
Metadata-Version: 2.1
Name: xbstrap
Version: $version
EOF
    : >"$metadata/RECORD"
fi

if ! grep -q '_util.try_mkdir(src.source_dir)' "$package/xbstrap/base.py"; then
    patch -s -d "$package" -p1 <"$tools_dir/../patches/xbstrap/0001-Create-raw-source-directories.patch"
fi

interpreter=python3
if ! python3 -c 'import colorama, jsonschema, yaml, zstandard' 2>/dev/null; then
    python_version="$(python3 -c 'import sys; print("%d.%d" % sys.version_info[:2])')"
    environment="$directory/venv-$python_version"

    if ! "$environment/bin/python" -c 'import colorama, jsonschema, yaml, zstandard' \
            2>/dev/null; then
        echo "creating an xbstrap environment in $environment" >&2
        rm -rf "$environment"
        python3 -m venv "$environment"
        "$environment/bin/python" -m pip install --quiet --disable-pip-version-check \
            colorama jsonschema pyyaml zstandard
    fi
    interpreter="$environment/bin/python"
fi

# xbstrap keeps its scratch directory at a fixed path in /tmp, so two builds
# running at the same time -- different architectures in different build
if command -v flock >/dev/null 2>&1; then
    exec flock "${AETHER_XBSTRAP_LOCK:-/tmp/xbstrap.lock}" \
        env PYTHONPATH="$package${PYTHONPATH:+:$PYTHONPATH}" \
        "$interpreter" -m xbstrap "$@"
fi
exec env PYTHONPATH="$package${PYTHONPATH:+:$PYTHONPATH}" \
    "$interpreter" -m xbstrap "$@"
