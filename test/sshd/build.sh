#!/bin/sh
#
# Build the SSH server harness (harness.c) with the system C compiler.
# Usage: test/sshd/build.sh [path-to-pico-sdk] -> prints the binary's path
#
# Needs the SDK's lwIP and mbedTLS submodules. mbedTLS is built with the
# library's own configuration (lib_pico_usb/ssh/mbedtls_config.h), lwIP
# with the library's lwipopts.h, so the harness runs what the device runs.
# EXTRA_CFLAGS is added to the harness's compile (run.sh shortens the login
# grace time with it).

set -e

HERE=$(cd "$(dirname "$0")" && pwd)
LIB="$HERE/../../lib_pico_usb"
SDK=${1:-${PICO_SDK_PATH:-$HOME/pico-sdk}}
LWIP="$SDK/lib/lwip"
MBEDTLS="$SDK/lib/mbedtls"
OUT=${OUT:-${TMPDIR:-/tmp}/lib_pico_usb_sshd_harness}

for dir in "$LWIP/src/include/lwip" "$MBEDTLS/include/mbedtls"; do
    if [ ! -d "$dir" ]; then
        echo "missing $dir: git -C $SDK submodule update --init lib/lwip lib/mbedtls" >&2
        exit 1
    fi
done

OBJ=${TMPDIR:-/tmp}/lib_pico_usb_sshd_mbedtls
mkdir -p "$OBJ"

MBEDTLS_FLAGS="-I$LIB/ssh -I$MBEDTLS/include -DMBEDTLS_CONFIG_FILE=\"mbedtls_config.h\""

# mbedTLS once: its unused modules compile to nothing under this config
if [ ! -f "$OBJ/libmbedcrypto.a" ]; then
    for src in "$MBEDTLS"/library/*.c; do
        # shellcheck disable=SC2086
        ${CC:-cc} -O2 -c $MBEDTLS_FLAGS -I"$MBEDTLS/library" "$src" -o "$OBJ/$(basename "$src" .c).o"
    done
    ar rcs "$OBJ/libmbedcrypto.a" "$OBJ"/*.o
fi

# shellcheck disable=SC2086
${CC:-cc} -std=gnu11 -g -O1 -Wall -Wextra -Wno-unused-parameter \
    -fsanitize=address,undefined -fno-omit-frame-pointer $EXTRA_CFLAGS \
    -DPICO_USB_HOST_TEST=1 -DPICO_USB_NCM_LWIP_ADDRESSING=0 \
    -I"$HERE/stubs" -I"$HERE/../host" -I"$HERE/../host/stubs" \
    -I"$LIB/include" -I"$LIB/core" -I"$LIB/sshd" -I"$LIB/lwip" -I"$LWIP/src/include" \
    -I"$SDK/src/rp2040/hardware_regs/include" -I"$SDK/src/rp2040/hardware_structs/include" \
    $MBEDTLS_FLAGS \
    "$HERE/harness.c" \
    "$LIB/sshd/usb_ncm_sshd.c" "$LIB/sshd/sshd_codec.c" "$LIB/sshd/sshd_crypto.c" "$LIB/sshd/sshd_hostkey.c" \
    "$LIB/core/usb_ring_buffer.c" \
    "$LWIP"/src/core/*.c "$LWIP"/src/core/ipv4/*.c "$LWIP/src/netif/ethernet.c" \
    "$OBJ/libmbedcrypto.a" -o "$OUT"

echo "$OUT"
