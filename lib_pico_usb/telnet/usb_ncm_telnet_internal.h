/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef USB_NCM_TELNET_INTERNAL_H
#define USB_NCM_TELNET_INTERNAL_H

#include <stdbool.h>

/* True on the core that called usb_ncm_telnet_init(), outside interrupts:
 * the one context from which lwIP may be called */
bool usb_ncm_telnet_on_lwip_context(void);

#endif
