#!/bin/sh
#
# Compile every library source, and every example's main.c, for both chips
# with clang's bare-metal ARM targets against the Pico SDK headers, with
# -Wall -Wextra. No linking: this catches type, prototype and warning
# problems when no arm-none-eabi-gcc is to hand.
# Usage: test/syntax_check.sh [path-to-pico-sdk]
#
# The SDK's two CMake-generated headers (pico/config_autogen.h and
# pico/version.h) are stubbed in a scratch directory.
#
# The lwIP layer (lib_pico_usb/lwip, and the lwIP examples) is included when
# the SDK's lwIP submodule has been fetched, and skipped with a note when it
# has not - the same arrangement as test/host/run.sh, so that a clone
# without submodules can still check the frame layer.

set -e

HERE=$(cd "$(dirname "$0")" && pwd)
LIB="$HERE/../lib_pico_usb"
SDK=${1:-${PICO_SDK_PATH:-$HOME/pico-sdk}}
SCRATCH=$(mktemp -d)

trap 'rm -rf "$SCRATCH"' EXIT

mkdir -p "$SCRATCH/pico" "$SCRATCH/libc/sys"

sdk_version() {
    grep "set(PICO_SDK_VERSION_$1 " "$SDK/pico_sdk_version.cmake" | sed 's/[^0-9]//g'
}

cat > "$SCRATCH/pico/version.h" <<EOF
#define PICO_SDK_VERSION_MAJOR $(sdk_version MAJOR)
#define PICO_SDK_VERSION_MINOR $(sdk_version MINOR)
#define PICO_SDK_VERSION_REVISION $(sdk_version REVISION)
#define PICO_SDK_VERSION_STRING "$(sdk_version MAJOR).$(sdk_version MINOR).$(sdk_version REVISION)"
EOF

# Minimal libc headers: clang's bare-metal target has no newlib here
cat > "$SCRATCH/libc/string.h" <<'EOF'
#pragma once
#include <stddef.h>
void *memset(void *, int, size_t); void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t); int memcmp(const void *, const void *, size_t);
size_t strlen(const char *); int strcmp(const char *, const char *); char *strcpy(char *, const char *);
EOF
cat > "$SCRATCH/libc/stdio.h" <<'EOF'
#pragma once
#include <stddef.h>
#include <stdarg.h>
typedef struct FILE FILE;
int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
int puts(const char *); int putchar(int); int getchar(void); int vprintf(const char *, va_list);
int snprintf(char *, size_t, const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);
extern FILE *stdout;
int fflush(FILE *); size_t fwrite(const void *, size_t, size_t, FILE *);
EOF
cat > "$SCRATCH/libc/stdlib.h" <<'EOF'
#pragma once
#include <stddef.h>
void *malloc(size_t); void *calloc(size_t, size_t); void free(void *); void abort(void); void exit(int);
EOF
cat > "$SCRATCH/libc/assert.h" <<'EOF'
#pragma once
#define assert(x) ((void) 0)
#define static_assert _Static_assert
EOF
cat > "$SCRATCH/libc/limits.h" <<'EOF'
#pragma once
#include_next <limits.h>
EOF
# The examples include build_version.h, which their CMakeLists.txt
# generates at build time from the git commit
cat > "$SCRATCH/build_version.h" <<'EOF'
#define BUILD_GIT_HASH "syntaxchk"
EOF

# lwIP's arch.h includes <inttypes.h> for its PRI* format macros, and
# clang's freestanding inttypes.h forwards to a C library that is not here
cat > "$SCRATCH/libc/inttypes.h" <<'EOF'
#pragma once
#include <stdint.h>
#define PRId8 "d"
#define PRIi8 "i"
#define PRIu8 "u"
#define PRIx8 "x"
#define PRIX8 "X"
#define PRId16 "d"
#define PRIi16 "i"
#define PRIu16 "u"
#define PRIx16 "x"
#define PRIX16 "X"
#define PRId32 "ld"
#define PRIi32 "li"
#define PRIu32 "lu"
#define PRIx32 "lx"
#define PRIX32 "lX"
#define PRId64 "lld"
#define PRIi64 "lli"
#define PRIu64 "llu"
#define PRIx64 "llx"
#define PRIX64 "llX"
#define PRIdPTR "d"
#define PRIuPTR "u"
#define PRIxPTR "x"
#define PRIXPTR "X"
#define PRIdMAX "lld"
#define PRIuMAX "llu"
EOF

cat > "$SCRATCH/libc/ctype.h" <<'EOF'
#pragma once
int isdigit(int); int isxdigit(int); int isspace(int); int isprint(int);
int isalpha(int); int isalnum(int); int isupper(int); int islower(int);
int toupper(int); int tolower(int);
EOF

cat > "$SCRATCH/libc/math.h" <<'EOF'
#pragma once
float sinf(float); float cosf(float);
EOF
cat > "$SCRATCH/libc/time.h" <<'EOF'
#pragma once
#include <stddef.h>
typedef long long time_t;
struct tm { int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst; };
struct timespec { time_t tv_sec; long tv_nsec; };
size_t strftime(char *, size_t, const char *, const struct tm *);
EOF
cat > "$SCRATCH/libc/sys/time.h" <<'EOF'
#pragma once
#include <time.h>
struct timeval { time_t tv_sec; long tv_usec; };
EOF
cat > "$SCRATCH/libc/sys/types.h" <<'EOF'
#pragma once
#include <stdint.h>
#include <stddef.h>
typedef int ssize_t;
EOF
cat > "$SCRATCH/libc/sys/cdefs.h" <<'EOF'
#pragma once
#define __CONCAT1(x, y) x##y
#define __CONCAT(x, y) __CONCAT1(x, y)
#define __STRING(x) #x
#define __always_inline inline __attribute__((__always_inline__))
#define __unused __attribute__((__unused__))
#define __noinline __attribute__((__noinline__))
#define __used __attribute__((__used__))
#define __packed __attribute__((__packed__))
#define __aligned(x) __attribute__((__aligned__(x)))
#define __weak __attribute__((weak))
#define __printflike(a, b) __attribute__((format(printf, a, b)))
EOF

# lwIP is a git submodule of the SDK; an un-fetched one leaves lib/lwip
# empty. $SDK/src/rp2_common/pico_lwip/include, which carries lwIP's
# arch/cc.h, is already picked up by the rp2_common glob below.
LWIP="$SDK/lib/lwip"
LWIP_SOURCES=""
LWIP_INCLUDES=""
TELNET_SOURCES=""

if [ -f "$LWIP/src/include/lwip/init.h" ]; then
    LWIP_INCLUDES="-I$LIB/lwip -I$LWIP/src/include"
    LWIP_SOURCES="$LIB/lwip"
    TELNET_SOURCES="$LIB/telnet"
else
    echo "note: $LWIP is empty, so the lwIP sources are skipped."
    echo "      git -C $SDK submodule update --init lib/lwip"
fi

# The SSH client and server need lwIP and mbedTLS, another SDK submodule,
# built with lib_pico_usb/ssh/mbedtls_config.h through the SDK's
# pico_mbedtls_config.h, as lib_pico_usb/CMakeLists.txt sets up
# pico_usb_ncm_ssh_crypto.
MBEDTLS="$SDK/lib/mbedtls"
SSH_SOURCES=""
SSH_FLAGS=""

if [ -n "$LWIP_SOURCES" ] && [ -f "$MBEDTLS/include/mbedtls/mbedtls_config.h" ]; then
    SSH_SOURCES="$LIB/ssh $LIB/sshd"
    SSH_FLAGS="-isystem $MBEDTLS/include -I$LIB/ssh -I$LIB/sshd"
    SSH_FLAGS="$SSH_FLAGS -DMBEDTLS_CONFIG_FILE=\"pico_mbedtls_config.h\""
else
    echo "note: lwIP or $MBEDTLS is missing, so the SSH client and server are skipped."
    echo "      git -C $SDK submodule update --init lib/mbedtls"
fi

common_includes() {
    chip=$1
    printf -- "-I%s " "$SCRATCH" "$SCRATCH/libc" "$SDK/src/boards/include" "$LIB/include" "$LIB/core"
    for d in "$SDK"/src/common/*/include "$SDK"/src/rp2_common/*/include "$SDK"/src/rp2_common/pico_fix/*/include "$SDK"/src/$chip/*/include; do
        printf -- "-I%s " "$d"
    done
    printf -- "%s " $LWIP_INCLUDES
}

check_chip() {
    chip=$1
    board=$2
    target=$3
    cpu=$4
    defines=$5

    printf '#include "boards/%s.h"\n#include "cmsis/rename_exceptions.h"\n' "$board" > "$SCRATCH/pico/config_autogen.h"

    echo "== $chip ($board, $cpu)"
    failed=0
    for src in "$LIB"/core/*.c "$LIB"/cdc/*.c "$LIB"/hid/*.c "$LIB"/ncm/*.c "$LIB"/msc/*.c "$LIB"/multicore/*.c \
               ${LWIP_SOURCES:+"$LWIP_SOURCES"/*.c} ${TELNET_SOURCES:+"$TELNET_SOURCES"/*.c}; do
        [ -f "$src" ] || continue
        if ! clang --target="$target" -mcpu="$cpu" -mthumb -ffreestanding -std=gnu11 -fsyntax-only \
                -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wconversion \
                -Wno-unused-parameter -Wno-sign-conversion \
                -DPICO_ON_DEVICE=1 -DLIB_PICO_STDIO=1 -DPICO_32BIT=1 $defines \
                $(common_includes "$chip") "$src"; then
            failed=1
        fi
    done

    for src in $(for d in $SSH_SOURCES; do echo "$d"/*.c; done); do
        [ -f "$src" ] || continue
        if ! clang --target="$target" -mcpu="$cpu" -mthumb -ffreestanding -std=gnu11 -fsyntax-only \
                -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wconversion \
                -Wno-unused-parameter -Wno-sign-conversion \
                -DPICO_ON_DEVICE=1 -DLIB_PICO_STDIO=1 -DPICO_32BIT=1 $defines $SSH_FLAGS \
                $(common_includes "$chip") "$src"; then
            failed=1
        fi
    done

    # The examples, which are what anyone reads first: -Wconversion is left
    # off for these, since they are written for clarity over strictness.
    #
    # Every .c in an example, not only main.c: examples/ncm_http keeps its
    # HTTP logic in http_server.c so that test/host/run.sh can call it, and a
    # file that only the host build ever compiled would be checked for x86-64
    # and never for either target.
    for src in "$HERE"/../examples/*/*.c; do
        [ -f "$src" ] || continue

        # The lwIP examples cannot be checked without lwIP's headers, and
        # ncm_ntp has to be checked with the definitions its CMakeLists.txt
        # passes: the addressing mode decides which half of the library's
        # headers it sees, and the SNTP settings arrive through the
        # lwipopts hook. Checked without them it fails on macros that are
        # genuinely absent, which says nothing about the example.
        example_defines=""

        case "$src" in
            */ncm_ntp/*.c)
                [ -n "$LWIP_INCLUDES" ] || continue
                example_defines="-DPICO_USB_NCM_LWIP_ADDRESSING=2"
                example_defines="$example_defines -DPICO_USB_NCM_LWIPOPTS_EXTRA=\"ntp_lwipopts.h\""
                example_defines="$example_defines -I$HERE/../examples/ncm_ntp"
                ;;
            # ncm_http is ncm_ntp's definitions plus its own: the HTTP
            # server's sizes reach both of its sources through CMake, and a
            # check without them fails on macros that are genuinely absent -
            # which says nothing about the example. HTTP_WRITE_CHUNK_MAX is
            # left out deliberately, so that the default - TCP_MSS, which
            # comes from lwIP rather than from CMake - is what gets checked.
            */ncm_http/*.c)
                [ -n "$LWIP_INCLUDES" ] || continue
                example_defines="-DPICO_USB_NCM_LWIP_ADDRESSING=2"
                example_defines="$example_defines -DPICO_USB_NCM_LWIPOPTS_EXTRA=\"http_lwipopts.h\""
                example_defines="$example_defines -I$HERE/../examples/ncm_http"
                example_defines="$example_defines -DHTTP_PORT=80 -DHTTP_REFRESH_SECONDS=5"
                example_defines="$example_defines -DHTTP_MAX_CONNECTIONS=3 -DHTTP_BODY_MAX=3584"
                example_defines="$example_defines -DHTTP_TEMPERATURE=1"
                ;;
            # ncm_iperf is the same shape again, and its lwipopts hook
            # matters more than the others': that header is the only place
            # in the tree that *overrides* the library's TCP window and
            # buffer pools, so a check without it would compile the example
            # against sizes it never actually runs with. IPERF_TCP_WND_SEGMENTS
            # and the rest are left out deliberately, so that the defaults
            # in iperf_lwipopts.h are what gets checked rather than values
            # supplied here - the same reasoning as HTTP_WRITE_CHUNK_MAX
            # above.
            # ssh_client uses static addressing, which changes the lwIP
            # configuration structure it fills in
            # ssh_server is given what its CMakeLists.txt passes
            */ssh_server/*.c)
                [ -n "$SSH_SOURCES" ] || continue
                example_defines="-DPICO_USB_NCM_LWIP_ADDRESSING=2"
                example_defines="$example_defines -DPICO_USB_NCM_LWIPOPTS_EXTRA=\"sshd_lwipopts.h\""
                example_defines="$example_defines -I$HERE/../examples/ssh_server"
                example_defines="$example_defines -DSSH_SERVER_MDNS=1 -DMDNS_NAME=\"rp2350\""
                example_defines="$example_defines -DSSH_USER=\"pico\" -DSSH_PASSWORD_SHA256=0x01,0x02"
                example_defines="$example_defines -DUF2_VERSION=\"V01\" -DDEVICE_VERSION=0x0100"
                ;;
            # msc_flash is given what its CMakeLists.txt passes
            */msc_flash/*.c)
                example_defines="-DUF2_VERSION=\"V01\" -DDEVICE_VERSION=0x0100"
                example_defines="$example_defines -DPICO_USB_MAX_CLASS_INSTANCES=2"
                ;;
            */ssh_client/*.c)
                [ -n "$SSH_SOURCES" ] || continue
                example_defines="-DPICO_USB_NCM_LWIP_ADDRESSING=0"
                ;;
            */ncm_iperf/*.c)
                [ -n "$LWIP_INCLUDES" ] || continue
                example_defines="-DPICO_USB_NCM_LWIP_ADDRESSING=2"
                example_defines="$example_defines -DPICO_USB_NCM_LWIPOPTS_EXTRA=\"iperf_lwipopts.h\""
                example_defines="$example_defines -I$HERE/../examples/ncm_iperf"
                example_defines="$example_defines -DIPERF_TEMPERATURE=1"
                ;;
        esac
        if ! clang --target="$target" -mcpu="$cpu" -mthumb -ffreestanding -std=gnu11 -fsyntax-only \
                -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
                -Wno-unused-parameter \
                -DPICO_ON_DEVICE=1 -DLIB_PICO_STDIO=1 -DPICO_32BIT=1 -DUSB_IRQ_CORE=0 \
                -DPICO_BOARD="\"$board\"" $defines $example_defines \
                $(common_includes "$chip") "$src"; then
            failed=1
        fi
    done

    # ncm_http again with the SSH console, the other side of its #if
    if [ -n "$SSH_SOURCES" ]; then
        if ! clang --target="$target" -mcpu="$cpu" -mthumb -ffreestanding -std=gnu11 -fsyntax-only \
                -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
                -Wno-unused-parameter \
                -DPICO_ON_DEVICE=1 -DLIB_PICO_STDIO=1 -DPICO_32BIT=1 -DUSB_IRQ_CORE=0 \
                -DPICO_BOARD="\"$board\"" $defines \
                -DPICO_USB_NCM_LWIP_ADDRESSING=2 -DPICO_USB_NCM_LWIPOPTS_EXTRA=\"http_lwipopts.h\" \
                -I"$HERE/../examples/ncm_http" -DHTTP_PORT=80 -DHTTP_REFRESH_SECONDS=5 \
                -DHTTP_MAX_CONNECTIONS=3 -DHTTP_BODY_MAX=3584 -DHTTP_TEMPERATURE=1 \
                -DHTTP_CONSOLE_SSH=1 -DHTTP_SSH_USER=\"pico\" -DHTTP_SSH_PASSWORD_SHA256=0x01,0x02 \
                $(common_includes "$chip") "$HERE/../examples/ncm_http/main.c"; then
            failed=1
        fi
    fi

    return $failed
}

status=0
check_chip rp2040 pico armv6m-none-eabi cortex-m0plus "-DPICO_RP2040=1 -DLIB_PICO_FIX_RP2040_USB_DEVICE_ENUMERATION=1 -DPICO_RP2040_B0_SUPPORTED=1 -DPICO_RP2040_B1_SUPPORTED=1" || status=1
check_chip rp2350 pico2 armv8m.main-none-eabi cortex-m33 "-DPICO_RP2350=1 -DPICO_RP2350A=1" || status=1

# memcpy() / memset() must never touch the USB DPRAM: on RP2350 they can
# make unaligned accesses there, which fault. Use usb_dpram_write() / _read().
echo "== DPRAM access"
if grep -nE "mem(cpy|set|move)\([^;]*(usb_dpram|ep0_buf|dpram_for)" "$LIB"/core/*.c "$LIB"/cdc/*.c "$LIB"/hid/*.c "$LIB"/ncm/*.c "$LIB"/multicore/*.c ${LWIP_SOURCES:+"$LWIP_SOURCES"/*.c}; then
    echo "memcpy/memset on USB DPRAM found (above): use usb_dpram_write() / usb_dpram_read()"
    status=1
fi

if [ $status -eq 0 ]; then
    echo "syntax check passed"
fi
exit $status
