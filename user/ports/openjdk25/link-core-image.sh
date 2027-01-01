#!/bin/sh
# Link a bootable Aether Java runtime with the Java compiler.
set -eu

if [ "$#" -ne 3 ]; then
    echo "usage: sh $0 <configured-openjdk-source> <host-jdk> <image-directory>" >&2
    exit 2
fi

source=$(realpath "$1")
host=$(realpath "$2")
image=$(realpath -m "$3")
configuration="$source/build/aether-native"
spec="$configuration/spec.gmk"
temporary=$(mktemp -d "$(dirname "$image")/.aether-jlink.XXXXXXXX")
trap 'rm -rf -- "$temporary"' EXIT
trap 'exit 1' HUP INT TERM

setting() {
    awk -v key="$1" '$1 == key && $2 == ":=" { print $3; exit }' "$spec"
}

host_os=$(setting OPENJDK_BUILD_OS)
host_cpu=$(setting OPENJDK_BUILD_CPU)
host_bits=$(setting OPENJDK_BUILD_CPU_BITS)
host_endian=$(setting OPENJDK_BUILD_CPU_ENDIAN)
platform=$(setting OPENJDK_MODULE_TARGET_PLATFORM)
version=$(setting VERSION_NUMBER)
case "$host_os" in
    macosx) host_os=macos ;;
esac
case "$host_cpu" in
    x86_64|amd64) host_cpu=x64 ;;
esac

# jlink uses the host tools. Teach the host OS enum about the cross target
# while preserving the build machine's OS and architecture properties.
host_sources="$temporary/host-patch/jdk/internal/util"
shared="$source/src/java.base/share/classes/jdk/internal/util"
mkdir -p "$host_sources" "$temporary/host-classes" "$temporary/jmods"
cp "$shared/OperatingSystem.java" "$host_sources/"
sed -e "s/@@OPENJDK_TARGET_OS@@/$host_os/g"     -e "s/@@OPENJDK_TARGET_CPU@@/$host_cpu/g"     -e "s/@@OPENJDK_TARGET_CPU_BITS@@/$host_bits/g"     -e "s/@@OPENJDK_TARGET_CPU_ENDIAN@@/$host_endian/g"     "$shared/PlatformProps.java.template" >"$host_sources/PlatformProps.java"
"$host/bin/javac" --patch-module "java.base=$temporary/host-patch"     -d "$temporary/host-classes" "$host_sources/"*.java

for module in java.base java.compiler java.logging java.xml jdk.compiler               jdk.internal.opt jdk.zipfs; do
    set -- --class-path "$configuration/jdk/modules/$module"         --module-version "$version" --exclude '**{_the.*,_*.marker*}'
    case "$module" in
        java.base)
            set -- "$@" --target-platform "$platform" --config "$configuration/jdk/conf"                 --libs "$configuration/support/modules_libs/$module"
            ;;
    esac
    if [ -d "$configuration/support/modules_cmds/$module" ]; then
        set -- "$@" --cmds "$configuration/support/modules_cmds/$module"
    fi
    "$host/bin/jmod" create "$@" "$temporary/jmods/$module.jmod"
done

"$host/bin/jlink" "-J--patch-module=java.base=$temporary/host-classes"     --module-path "$temporary/jmods"     --add-modules java.base,java.logging,java.xml,jdk.compiler,jdk.zipfs     --compress zip-6 --output "$image"

find "$image/lib" -type f -name '*.so' -exec chmod a+x {} +
