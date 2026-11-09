#!/bin/sh
set -eu

tools_dir="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$tools_dir/../.." && pwd)"
. "$tools_dir/toolchain.sh" "$AETHER_ARCH"
: "${AETHER_SOURCE:?AETHER_SOURCE must name libspdm}"
: "${AETHER_MBEDTLS_SOURCE:?AETHER_MBEDTLS_SOURCE must name Mbed TLS}"
: "${AETHER_NVIDIA_SOURCE:?AETHER_NVIDIA_SOURCE must name NVIDIA source}"
: "${AETHER_BUILD:?AETHER_BUILD must be set}"
: "${DESTDIR:?DESTDIR must be set}"

port="$root/drivers/gpu/nvidia-open/crypto"
sdk="$AETHER_NVIDIA_SOURCE/src/nvidia/src/libraries/libspdm"
mkdir -p "$AETHER_BUILD"

compile() {
    "$AETHER_CC" --target="$AETHER_BARE_TRIPLE" $AETHER_BARE_CFLAGS \
        -std=c11 -O2 -g -ffreestanding -fno-builtin -fno-stack-protector \
        -ffunction-sections -fdata-sections -Wall -Wextra \
        -Wno-unused-parameter -Wno-incompatible-pointer-types-discards-qualifiers \
        -D'MBEDTLS_CONFIG_FILE="nvidia-crypto-config.h"' \
        -D'LIBSPDM_CONFIG=<nvspdm_rmconfig.h>' \
        -I"$port/include" -I"$root/sys/include" \
        -I"$root/sys/libnative/include" -I"$AETHER_MBEDTLS_SOURCE/include" \
        -I"$AETHER_NVIDIA_SOURCE/src/common/sdk/nvidia/inc" \
        -I"$AETHER_NVIDIA_SOURCE/src/common/inc" \
        -I"$sdk/nvidia" -I"$sdk/3.5.0/include" -I"$sdk/3.5.0/include/hal" \
        -I"$sdk/3.5.0/os_stub/include" -I"$sdk/3.5.0/os_stub" \
        -I"$AETHER_SOURCE/os_stub/cryptlib_mbedtls" -c "$1" -o "$2"
}

objects=
for source in "$AETHER_MBEDTLS_SOURCE"/library/*.c; do
    object="$AETHER_BUILD/mbedtls-${source##*/}.o"
    compile "$source" "$object"
    objects="$objects $object"
done
for file in cipher/aead_aes_gcm.c der/der.c hash/sha.c hmac/hmac_sha.c \
    kdf/hkdf_sha.c pem/pem.c pk/ec.c pk/rsa_basic.c pk/rsa_ext.c pk/x509.c; do
    object="$AETHER_BUILD/libspdm-${file##*/}.o"
    compile "$AETHER_SOURCE/os_stub/cryptlib_mbedtls/$file" "$object"
    objects="$objects $object"
done
compile "$port/platform.c" "$AETHER_BUILD/platform.o"
mkdir -p "$DESTDIR/usr/lib" "$DESTDIR/usr/include/nvidia-crypto"
rm -f "$DESTDIR/usr/lib/libnvidia-crypto.a"
# shellcheck disable=SC2086
"$AETHER_AR" rcs "$DESTDIR/usr/lib/libnvidia-crypto.a" $objects "$AETHER_BUILD/platform.o"
cp -R "$AETHER_MBEDTLS_SOURCE/include/mbedtls" "$DESTDIR/usr/include/nvidia-crypto/"
for library in libspdm mbedtls; do
    licenses="$DESTDIR/usr/share/licenses/nvidia-crypto/$library"
    mkdir -p "$licenses"
    if [ "$library" = libspdm ]; then
        cp "$AETHER_SOURCE/LICENSE.md" "$licenses/"
    else
        cp "$AETHER_MBEDTLS_SOURCE/LICENSE" "$licenses/"
    fi
done
