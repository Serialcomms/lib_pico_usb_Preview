/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * mbedTLS's timing module (MBEDTLS_TIMING_ALT) needs only these structure
 * definitions from here: the SSL timeout functions, which use them, are not
 * built, and nothing in this library calls them.
 */

#ifndef PICO_USB_SSH_TIMING_ALT_H
#define PICO_USB_SSH_TIMING_ALT_H

#include <stdint.h>

struct mbedtls_timing_hr_time {
    unsigned char opaque[32];
};

typedef struct mbedtls_timing_delay_context {
    struct mbedtls_timing_hr_time timer;
    uint32_t int_ms;
    uint32_t fin_ms;
} mbedtls_timing_delay_context;

#endif /* PICO_USB_SSH_TIMING_ALT_H */
