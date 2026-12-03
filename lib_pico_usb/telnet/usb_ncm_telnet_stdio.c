/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Pico SDK stdio driver on top of the network console.
 *
 * Output never waits. A wait for TCP from the main loop could never end,
 * because only the main loop's call to usb_ncm_telnet_poll() sends it.
 * A flush hands what TCP will take to lwIP and returns.
 *
 * Input runs the full network poll. A blocking read such as
 * getchar() loops on in_chars(), and on the main loop's core nothing else
 * would run usb_ncm_lwip_poll() meanwhile, so the input could never
 * arrive. So in_chars() runs the poll itself, but only in that one
 * context, and not when it was reached from inside a poll already (a
 * callback that reads input).
 */

#include "pico_usb/usb_ncm_telnet.h"
#include "pico_usb/usb_ncm_lwip.h"
#include "usb_ncm_telnet_internal.h"

#include "pico/stdio.h"
#include "pico/stdio/driver.h"

static bool stdio_bound;
static bool polling;

static void poll_network_if_safe(void) {
    if (polling || !usb_ncm_telnet_on_lwip_context()) {
        return;
    }

    polling = true;
    usb_ncm_lwip_poll();
    usb_ncm_telnet_poll();
    polling = false;
}

static void telnet_out_chars(const char *buf, int len) {
    if (len > 0) {
        usb_ncm_telnet_write((const uint8_t *) buf, (uint32_t) len);
    }
}

/* The SDK flushes after every printf() and puts(). Only the output is sent
 * here, not a full network poll, and nothing at all from inside lwIP (a
 * callback that prints): the main loop's poll sends it shortly after. */
static void telnet_out_flush(void) {
    if (usb_ncm_telnet_on_lwip_context() && !usb_ncm_lwip_in_poll()) {
        usb_ncm_telnet_poll();
    }
}

static int telnet_in_chars(char *buf, int len) {
    uint32_t count;

    if (len <= 0) {
        return PICO_ERROR_NO_DATA;
    }

    count = usb_ncm_telnet_read((uint8_t *) buf, (uint32_t) len);
    if (count == 0) {
        poll_network_if_safe();
        count = usb_ncm_telnet_read((uint8_t *) buf, (uint32_t) len);
    }

    return count > 0 ? (int) count : PICO_ERROR_NO_DATA;
}

static stdio_driver_t telnet_stdio_driver = {
    .out_chars = telnet_out_chars,
    .out_flush = telnet_out_flush,
    .in_chars = telnet_in_chars,
#if PICO_STDIO_ENABLE_CRLF_SUPPORT
    .crlf_enabled = PICO_STDIO_DEFAULT_CRLF,
#endif
};

bool usb_ncm_telnet_stdio_init(void) {
    if (stdio_bound) {
        return false;
    }

    stdio_bound = true;
    stdio_set_driver_enabled(&telnet_stdio_driver, true);
    return true;
}
