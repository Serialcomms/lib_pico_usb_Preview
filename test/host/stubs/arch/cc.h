/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * lwIP's platform header for the host-side tests.
 *
 * On the device this comes from the Pico SDK (pico_lwip_arch), where
 * LWIP_PLATFORM_ASSERT is panic() and LWIP_RAND is the SDK's hardware
 * entropy. Neither exists on a PC, so this stands in with the host's own:
 * assert(), which under the sanitizers the tests are built with is what
 * turns an lwIP consistency failure into a test failure rather than silent
 * corruption, and rand(), seeded once so that a failing run can be
 * repeated.
 */

#ifndef LWIP_ARCH_CC_H
#define LWIP_ARCH_CC_H

#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

#define LWIP_PLATFORM_ASSERT(message) \
    do { \
        printf("lwIP assertion: %s at %s:%d\n", (message), __FILE__, __LINE__); \
        abort(); \
    } while (0)

#define LWIP_PLATFORM_DIAG(x) \
    do { printf x; } while (0)

/* Not the entropy the device has, and it does not need to be: nothing in
 * these tests depends on a TCP initial sequence number being unguessable,
 * and a repeatable one makes a failure repeatable too. */
#define LWIP_RAND() ((u32_t) rand())

/* GCC and clang both take the packed attribute; the tests are built with
 * one or the other */
#define PACK_STRUCT_BEGIN
#define PACK_STRUCT_STRUCT __attribute__((packed))
#define PACK_STRUCT_END
#define PACK_STRUCT_FIELD(x) x

#endif /* LWIP_ARCH_CC_H */
