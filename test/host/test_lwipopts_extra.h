/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Added to the library's lwipopts.h for the host tests, as an application
 * with SNTP would add it: NTP servers from DHCP option 42, which the tests
 * check reach dhcp_set_ntp_servers().
 */

#undef LWIP_DHCP_GET_NTP_SRV
#define LWIP_DHCP_GET_NTP_SRV       PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
