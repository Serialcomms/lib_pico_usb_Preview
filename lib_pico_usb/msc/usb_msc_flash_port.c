/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The flash disk's access to the chip, through the Pico SDK.
 *
 * Reads on RP2350 use the uncached, untranslated XIP window, so that the
 * disk is found at its physical offset even when the program runs from a
 * partition with address translation, and nothing stale can come from the
 * cache. RP2040 has no translation, and the SDK flushes its cache after
 * every erase and program.
 */

#include "usb_msc_flash_port.h"
#include "pico_usb/usb_device.h"

#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/flash.h"
#include "pico/unique_id.h"

#define EXECUTE_TIMEOUT_MS  1000

#if PICO_RP2350
#define FLASH_VIEW_BASE     XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE
#else
#define FLASH_VIEW_BASE     XIP_BASE
#endif

extern char __flash_binary_end;

uint32_t msc_flash_port_size(void) {
    return PICO_FLASH_SIZE_BYTES;
}

uint32_t msc_flash_port_program_end(void) {
    return (uint32_t) ((uintptr_t) &__flash_binary_end - XIP_BASE);
}

const uint8_t *msc_flash_port_view(uint32_t offset) {
    return (const uint8_t *) (FLASH_VIEW_BASE + offset);
}

static void run_single_core(void (*fn)(void *), void *param) {
    uint32_t state = save_and_disable_interrupts();

    fn(param);
    restore_interrupts_from_disabled(state);
}

/* flash_safe_execute() refuses (PICO_ERROR_NOT_PERMITTED) with
 * pico_multicore linked and the other core not set up for lockout. That is
 * safe to override only if the other core is not running code: not if it
 * services the USB interrupt. An application that launches core 1 itself
 * must call flash_safe_execute_core_init() there. */
bool msc_flash_port_execute(void (*fn)(void *), void *param) {
    int rc = flash_safe_execute(fn, param, EXECUTE_TIMEOUT_MS);

    if (rc == PICO_ERROR_NOT_PERMITTED && usb_device_get_irq_core() == get_core_num()) {
        run_single_core(fn, param);
        return true;
    }

    return rc == PICO_OK;
}

void msc_flash_port_erase_sector(uint32_t offset) {
    flash_range_erase(offset, FLASH_SECTOR_SIZE);
}

void msc_flash_port_program_page(uint32_t offset, const uint8_t *data) {
    flash_range_program(offset, data, FLASH_PAGE_SIZE);
}

uint32_t msc_flash_port_serial(void) {
    pico_unique_board_id_t id;
    uint32_t serial = 0;

    pico_get_unique_board_id(&id);

    for (unsigned i = 0; i < PICO_UNIQUE_BOARD_ID_SIZE_BYTES; i++) {
        serial = (serial << 5 | serial >> 27) ^ id.id[i];
    }

    return serial;
}
