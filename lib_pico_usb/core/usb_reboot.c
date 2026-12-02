/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Rebooting without confusing the hub.
 *
 * A chip reset drops the D+ pull-up for only a few milliseconds before the
 * boot ROM or the next firmware raises it again. A hub reports port changes
 * only when the host polls it, which can be hundreds of milliseconds apart,
 * so it can miss the removal altogether: the host keeps the old device at
 * its old address while the new one waits at address 0, and enumeration
 * fails. Holding the device disconnected for PICO_USB_REBOOT_DISCONNECT_MS
 * first makes the reboot look like an unplug.
 */

#include "pico_usb/usb_device.h"
#include "pico_usb/usb_class.h"
#include "usb_internal.h"
#include "usb_platform.h"

#if !defined(PICO_USB_HOST_TEST)
#include "hardware/watchdog.h"
#include "pico/bootrom.h"
#endif

void usb_device_reboot(bool to_bootsel) {
    usb_device_disconnect();
    usb_wait_ms(PICO_USB_REBOOT_DISCONNECT_MS);
    usb_platform_reboot(to_bootsel);
}

void usb_device_reboot_after_status(bool to_bootsel) {
    usb_device.pending_reboot = to_bootsel ? USB_REBOOT_BOOTSEL : USB_REBOOT_APPLICATION;
}

static void reboot_if_pending(void) {
    usb_reboot_request_t request = usb_device.pending_reboot;

    if (request == USB_REBOOT_NONE) {
        return;
    }

    usb_device.pending_reboot = USB_REBOOT_NONE;
    usb_device_reboot(request == USB_REBOOT_BOOTSEL);
}

/* Interrupt context. The host has its answer, so the device may go. */
void usb_reboot_status_stage_done(void) {
    reboot_if_pending();
}

/* Interrupt context. The request will never complete now; reboot anyway,
 * since that is what the host asked for. */
void usb_reboot_bus_reset(void) {
    reboot_if_pending();
}

#if !defined(PICO_USB_HOST_TEST)

static void reboot_to_bootsel(void) {
#if defined(PICO_DEFAULT_LED_PIN)
#if defined(PICO_DEFAULT_LED_PIN_INVERTED) && PICO_DEFAULT_LED_PIN_INVERTED
    rom_reset_usb_boot_extra(PICO_DEFAULT_LED_PIN, 0, true);
#else
    rom_reset_usb_boot_extra(PICO_DEFAULT_LED_PIN, 0, false);
#endif
#else
    rom_reset_usb_boot_extra(-1, 0, false);
#endif
}

void usb_platform_reboot(bool to_bootsel) {
    if (to_bootsel) {
        reboot_to_bootsel();
    }

    watchdog_reboot(0, 0, 0);

    for (;;) {
        tight_loop_contents();
    }
}

#endif /* !PICO_USB_HOST_TEST */
