/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Device core: initialisation, the interrupt handler, bus events and the
 * device state machine (default / addressed / configured).
 */

#include <string.h>

#include "usb_internal.h"

usb_device_t usb_device;

/* ------------------------------------------------------------------------- */
/* Class registration                                                        */
/* ------------------------------------------------------------------------- */

bool usb_class_register(const usb_class_driver_t *driver, void *instance) {
    usb_class_instance_t *slot;

    if (driver == NULL || usb_device.class_count >= PICO_USB_MAX_CLASS_INSTANCES) {
        return false;
    }

    slot = &usb_device.classes[usb_device.class_count++];
    slot->driver = driver;
    slot->instance = instance;
    slot->first_interface = 0;

    return true;
}

static void notify_classes_configured(bool configured) {
    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        usb_class_instance_t *instance = &usb_device.classes[i];

        usb_device.current_class = i;
        if (instance->driver->configured != NULL) {
            instance->driver->configured(instance->instance, configured);
        }
    }

    usb_device.current_class = 0xFF;
}

static void notify_classes_suspended(bool suspended) {
    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        usb_class_instance_t *instance = &usb_device.classes[i];

        if (instance->driver->suspended != NULL) {
            instance->driver->suspended(instance->instance, suspended);
        }
    }
}

static void notify_classes_sof(uint16_t frame) {
    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        usb_class_instance_t *instance = &usb_device.classes[i];

        if (instance->driver->sof != NULL) {
            instance->driver->sof(instance->instance, frame);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* State changes                                                             */
/* ------------------------------------------------------------------------- */

static void leave_configured_state(void) {
    if (usb_device.state != USB_DEVICE_STATE_CONFIGURED) {
        return;
    }

    usb_device.state = USB_DEVICE_STATE_ADDRESSED;
    usb_endpoint_close_all();
    notify_classes_configured(false);

    if (usb_device.callbacks.configured != NULL) {
        usb_device.callbacks.configured(false);
    }
}

static void enter_configured_state(void) {
    usb_device.state = USB_DEVICE_STATE_CONFIGURED;
    notify_classes_configured(true);

    if (usb_device.callbacks.configured != NULL) {
        usb_device.callbacks.configured(true);
    }
}

/* SET_CONFIGURATION: 0 returns to the addressed state, 1 is our only
 * configuration. Re-selecting 1 restarts every interface. */
bool usb_device_set_configuration(uint8_t value) {
    if (value > 1) {
        return false;
    }

    leave_configured_state();

    if (value == 1) {
        enter_configured_state();
    }

    return true;
}

void usb_device_set_address_now(void) {
    usb_device.address = usb_device.pending_address;
    usb_device.pending_address = 0;
    usb_hw_set_address(usb_device.address);
    usb_device.state = (usb_device.address == 0) ? USB_DEVICE_STATE_DEFAULT : USB_DEVICE_STATE_ADDRESSED;
}

/* The host has gone away (bus reset, or we disconnected): the controller
 * has dropped every endpoint, so forget them and tell the classes */
static void drop_configuration(void) {
    bool was_configured = (usb_device.state == USB_DEVICE_STATE_CONFIGURED);

    usb_device.state = USB_DEVICE_STATE_DEFAULT;
    usb_endpoint_reset_all();

    if (was_configured) {
        notify_classes_configured(false);
        if (usb_device.callbacks.configured != NULL) {
            usb_device.callbacks.configured(false);
        }
    }
}

void usb_device_handle_bus_reset(void) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_BUS_RESET_BITS;
    usb_device.stats.bus_resets++;

    usb_reboot_bus_reset();
    drop_configuration();

    usb_device.address = 0;
    usb_device.pending_address = 0;
    usb_device.remote_wakeup_enabled = false;
    usb_device.suspended = false;
    usb_hw_set_address(0);
    usb_control_reset();

    if (usb_device.callbacks.bus_reset != NULL) {
        usb_device.callbacks.bus_reset();
    }

    usb_hw_apply_enumeration_fix();
}

static void handle_suspend(void) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_SUSPENDED_BITS;

    if (usb_device.suspended) {
        return;
    }

    usb_device.suspended = true;
    usb_device.stats.suspends++;
    notify_classes_suspended(true);

    if (usb_device.callbacks.suspended != NULL) {
        usb_device.callbacks.suspended(true);
    }
}

static void handle_resume(void) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_RESUME_BITS;

    if (!usb_device.suspended) {
        return;
    }

    usb_device.suspended = false;
    usb_device.stats.resumes++;
    notify_classes_suspended(false);

    if (usb_device.callbacks.suspended != NULL) {
        usb_device.callbacks.suspended(false);
    }
}

/* ------------------------------------------------------------------------- */
/* Disconnect                                                                */
/* ------------------------------------------------------------------------- */

/* Interrupt context, or the interrupt core with interrupts masked */
static void disconnect_now(void) {
    usb_hw_disconnect();
    drop_configuration();
    usb_device.state = USB_DEVICE_STATE_DETACHED;
    usb_device.suspended = false;
    usb_control_reset();
}

/* A disconnect asked for by the other core is carried out here */
static void handle_disconnect_request(void) {
    if (usb_device.disconnect_requested) {
        disconnect_now();
        usb_device.disconnect_requested = false;
    }
}

/* ------------------------------------------------------------------------- */
/* Interrupt handler                                                         */
/* ------------------------------------------------------------------------- */

/* Bit 2n of buf_status is endpoint n IN, bit 2n+1 is endpoint n OUT */
static void handle_buffer_status(void) {
    uint32_t status = usb_hw->buf_status;

    /* Clear first, so a completion that lands while we work is not lost */
    usb_hw_clear->buf_status = status;

    for (uint8_t number = 0; status != 0 && number < USB_HW_ENDPOINT_COUNT; number++) {
        uint32_t in_bit = 1u << (number * 2);
        uint32_t out_bit = in_bit << 1;

        if (status & in_bit) {
            if (number == 0) {
                usb_control_handle_buffer_done(true);
            } else {
                usb_endpoint_handle_buffer_done(number, true);
            }
        }

        if (status & out_bit) {
            if (number == 0) {
                usb_control_handle_buffer_done(false);
            } else {
                usb_endpoint_handle_buffer_done(number, false);
            }
        }

        status &= ~(in_bit | out_bit);
    }
}

#if PICO_USB_COUNT_ERRORS
static void handle_errors(uint32_t ints) {
    uint32_t clear = 0;

    if (ints & USB_INTS_ERROR_DATA_SEQ_BITS) {
        usb_device.stats.data_sequence_errors++;
        clear |= USB_SIE_STATUS_DATA_SEQ_ERROR_BITS;
    }
    if (ints & USB_INTS_ERROR_CRC_BITS) {
        usb_device.stats.crc_errors++;
        clear |= USB_SIE_STATUS_CRC_ERROR_BITS;
    }
    if (ints & USB_INTS_ERROR_BIT_STUFF_BITS) {
        usb_device.stats.bit_stuff_errors++;
        clear |= USB_SIE_STATUS_BIT_STUFF_ERROR_BITS;
    }
    if (ints & USB_INTS_ERROR_RX_TIMEOUT_BITS) {
        usb_device.stats.rx_timeouts++;
        clear |= USB_SIE_STATUS_RX_TIMEOUT_BITS;
    }
    if (ints & USB_INTS_ERROR_RX_OVERFLOW_BITS) {
        usb_device.stats.rx_overflows++;
        clear |= USB_SIE_STATUS_RX_OVERFLOW_BITS;
    }

    usb_hw_clear->sie_status = clear;
}

#define USB_INTS_ERROR_ALL ( \
    USB_INTS_ERROR_DATA_SEQ_BITS | USB_INTS_ERROR_CRC_BITS | USB_INTS_ERROR_BIT_STUFF_BITS | \
    USB_INTS_ERROR_RX_TIMEOUT_BITS | USB_INTS_ERROR_RX_OVERFLOW_BITS)
#endif

static void handle_sof(void) {
    uint16_t frame = (uint16_t) (usb_hw->sof_rd & USB_SOF_RD_BITS);

    /* Reading SOF_RD acknowledges the interrupt */
    usb_endpoint_handle_sof();

    if (usb_device.sof_callback_enabled) {
        notify_classes_sof(frame);
        if (usb_device.callbacks.sof != NULL) {
            usb_device.callbacks.sof(frame);
        }
    }
}

/* Everything but BUFF_STATUS: at most once per control transfer, bus event
 * or frame, never once per data packet */
#define USB_INTS_RARE ( \
    USB_INTS_TRANS_COMPLETE_BITS | USB_INTS_SETUP_REQ_BITS | USB_INTS_BUS_RESET_BITS | \
    USB_INTS_DEV_SUSPEND_BITS | USB_INTS_DEV_RESUME_FROM_HOST_BITS | USB_INTS_DEV_SOF_BITS | \
    USB_INTS_RARE_ERRORS)

#if PICO_USB_COUNT_ERRORS
#define USB_INTS_RARE_ERRORS USB_INTS_ERROR_ALL
#else
#define USB_INTS_RARE_ERRORS 0
#endif

static void handle_transaction_complete(void) {
    usb_hw_clear->sie_status = USB_SIE_STATUS_TRANS_COMPLETE_BITS;
    usb_control_handle_transaction_complete();
}

/* Out of line, so the per-packet path stays short.
 *
 * TRANS_COMPLETE first: it belongs to the status packet that came before
 * any SETUP or bus reset latched in the same interrupt, and the new
 * address must be in place before the next request (the host allows the
 * device 2 ms, USB 2.0 section 9.2.6.3). */
static __attribute__((noinline)) void handle_rare_events(uint32_t ints) {
    if (ints & USB_INTS_TRANS_COMPLETE_BITS) {
        handle_transaction_complete();
    }

    if (ints & USB_INTS_SETUP_REQ_BITS) {
        usb_control_handle_setup();
    }

    if (ints & USB_INTS_BUS_RESET_BITS) {
        usb_device_handle_bus_reset();
    }

    if (ints & USB_INTS_DEV_SUSPEND_BITS) {
        handle_suspend();
    }

    if (ints & USB_INTS_DEV_RESUME_FROM_HOST_BITS) {
        handle_resume();
    }

    if (ints & USB_INTS_DEV_SOF_BITS) {
        handle_sof();
    }

#if PICO_USB_COUNT_ERRORS
    if (ints & USB_INTS_ERROR_ALL) {
        handle_errors(ints);
    }
#endif
}

void usb_device_irq_handler(void) {
    uint32_t ints = usb_hw->ints;

    /* Thread code forces BUFF_STATUS to get our attention; the real buffer
     * status bits are read inside handle_buffer_status() */
    if (ints & USB_INTS_BUFF_STATUS_BITS) {
        usb_hw_clear->intf = USB_INTF_BUFF_STATUS_BITS;
        handle_buffer_status();
    }

    if (ints & USB_INTS_RARE) {
        handle_rare_events(ints);
    }

    handle_disconnect_request();
    usb_endpoint_run_requests();

    /* Code on the other core may be sleeping in __wfe() waiting for what
     * this interrupt has just done (data received, port opened ...) */
    usb_signal_event();
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

/* The USB interrupt is enabled on the core that calls this, and runs there
 * from then on */
void usb_device_init(const usb_device_config_t *config) {
    usb_device.config = *config;
    usb_device.state = USB_DEVICE_STATE_DETACHED;
    usb_device.current_class = 0xFF;
    usb_device.irq_core = usb_core_num();
    memset(&usb_device.stats, 0, sizeof(usb_device.stats));

    if (!usb_descriptors_build()) {
        panic("lib_pico_usb: descriptors do not fit (see PICO_USB_CONFIG_DESCRIPTOR_MAX)");
    }

    usb_hw_init();
    usb_endpoint_reset_all();
    usb_control_reset();

    if (!config->defer_connect) {
        usb_hw_connect();
    }
}

void usb_device_set_callbacks(const usb_device_callbacks_t *callbacks) {
    if (callbacks != NULL) {
        usb_device.callbacks = *callbacks;
    } else {
        memset(&usb_device.callbacks, 0, sizeof(usb_device.callbacks));
    }
}

void usb_device_connect(void) {
    usb_hw_connect();
}

/* Disconnect from the bus. Works from either core: on the core that
 * services the USB interrupt, masking interrupts keeps the handler out;
 * from the other core, the interrupt does the work and this waits for it. */
void usb_device_disconnect(void) {
    if (usb_core_num() == usb_device.irq_core) {
        uint32_t state = usb_critical_enter();
        disconnect_now();
        usb_critical_exit(state);
        return;
    }

    usb_device.disconnect_requested = true;
    usb_memory_barrier();
    usb_hw_force_interrupt();

    while (usb_device.disconnect_requested) {
        /* the other core's interrupt handler finishes in microseconds */
    }
}

bool usb_device_is_configured(void) {
    return usb_device.state == USB_DEVICE_STATE_CONFIGURED;
}

bool usb_device_is_suspended(void) {
    return usb_device.suspended;
}

uint8_t usb_device_get_address(void) {
    return usb_device.address;
}

uint16_t usb_device_get_frame_number(void) {
    return (uint16_t) (usb_hw->sof_rd & USB_SOF_RD_BITS);
}

bool usb_device_remote_wakeup_enabled(void) {
    return usb_device.remote_wakeup_enabled;
}

bool usb_device_remote_wakeup(void) {
    if (!usb_device.suspended || !usb_device.remote_wakeup_enabled) {
        return false;
    }

    usb_hw_signal_resume();

    return true;
}

void usb_device_enable_sof_callback(bool enable) {
    usb_device.sof_callback_enabled = enable;

    /* The E15 workaround may need SOF interrupts anyway */
    if (enable || usb_device.bulk_in_open_count == 0) {
        usb_hw_enable_sof_interrupt(enable);
    }
}

uint8_t usb_device_get_irq_core(void) {
    return usb_device.irq_core;
}

const usb_device_stats_t *usb_device_get_stats(void) {
    return &usb_device.stats;
}
