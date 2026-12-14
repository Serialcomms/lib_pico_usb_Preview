#!/bin/sh
#
# Build and run the host-side tests with the system C compiler.
# Usage: test/host/run.sh [path-to-pico-sdk]   (only the register headers are used)
#
# The lwIP layer is included when the SDK's lwIP submodule has been fetched
# (git -C $PICO_SDK_PATH submodule update --init lib/lwip). Without it the
# USB tests still build and run, and the lwIP ones are skipped with a note -
# so a clone without submodules can still prove the frame layer.

set -e

HERE=$(cd "$(dirname "$0")" && pwd)
LIB="$HERE/../../lib_pico_usb"
SDK=${1:-${PICO_SDK_PATH:-$HOME/pico-sdk}}
LWIP="$SDK/lib/lwip"
OUT=${TMPDIR:-/tmp}/lib_pico_usb_host_test

# One file from an example is built in with the library, which wants
# explaining. examples/ncm_http/http_server.c is that example's HTTP logic -
# request parsing, routing, and handing a response out in pieces - written
# with no lwIP and no SDK in it precisely so that these tests can call it.
# The lwIP callbacks that drive it stay in that example's main.c and are not
# built here; there is no TCP peer in this harness to drive them with. See
# the header comment in examples/ncm_http/http_server.h.
EXAMPLE_SOURCES="$HERE/../../examples/ncm_http/http_server.c"
EXAMPLE_INCLUDES="-I$HERE/../../examples/ncm_http"

LWIP_SOURCES=""
LWIP_INCLUDES=""
LWIP_DEFINES=""

if [ -f "$LWIP/src/include/lwip/init.h" ]; then
    # lwipopts.h comes from the library, so the tests exercise the same
    # configuration the device is built with rather than one written for
    # them: a pool size that is wrong on hardware should be wrong here too.
    LWIP_INCLUDES="-I$LIB/lwip -I$LWIP/src/include"
    LWIP_SOURCES="$LIB/lwip/*.c $LWIP/src/core/*.c $LWIP/src/core/ipv4/*.c $LWIP/src/netif/ethernet.c"
    LWIP_DEFINES="-DPICO_USB_HOST_TEST_LWIP=1 -DPICO_USB_NCM_LWIPOPTS_EXTRA=\"test_lwipopts_extra.h\""
else
    echo "note: $LWIP is empty, so the lwIP tests are skipped."
    echo "      git -C $SDK submodule update --init lib/lwip"
fi

# PICO_USB_NCM_LWIP_ADDRESSING is a compile-time choice - deliberately, so
# that "DHCP server and client at once" is not a state the library can be
# built in - so one binary cannot cover all three. The suite is therefore
# built and run once per mode, and test_main.c runs the tests that apply.
#
# The shared tests run in every mode, which is not waste: it proves the
# library builds and behaves in all three, and a mode-specific #if that
# accidentally removes something shared shows up as a falling count.
build_and_run() {
    mode_value=$1
    mode_name=$2

    # shellcheck disable=SC2086  # the source globs and flag lists must split
    ${CC:-cc} -std=gnu11 -g -O0 -Wall -Wextra -Wno-unused-parameter \
        -fsanitize=address,undefined -fno-omit-frame-pointer \
        -DPICO_USB_HOST_TEST=1 -DPICO_USB_MSC_RECONNECT_MS=1000 $LWIP_DEFINES \
        -DPICO_USB_NCM_LWIP_ADDRESSING="$mode_value" \
        -I"$LIB/include" -I"$LIB/core" -I"$LIB/msc" -I"$LIB/telnet" -I"$HERE" -I"$HERE/stubs" $LWIP_INCLUDES \
        $EXAMPLE_INCLUDES \
        -I"$SDK/src/rp2040/hardware_regs/include" -I"$SDK/src/rp2040/hardware_structs/include" \
        "$LIB"/core/*.c "$LIB"/cdc/*.c "$LIB"/hid/*.c "$LIB"/ncm/*.c "$LIB"/msc/usb_msc.c "$LIB"/msc/usb_msc_flash.c $LWIP_SOURCES \
        "$LIB"/telnet/usb_ncm_telnet_ring.c "$LIB"/telnet/usb_ncm_telnet_filter.c \
        "$LIB"/telnet/usb_ncm_telnet_options.c \
        $EXAMPLE_SOURCES "$HERE"/*.c -o "$OUT-$mode_name"

    echo "== addressing: $mode_name"
    "$OUT-$mode_name"
    echo
}

build_and_run 0 static
build_and_run 2 dhcp_client
