/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The SNTP settings for examples/ncm_ntp, reached through the library's
 * lwipopts.h rather than replacing it:
 *
 *   cmake -DPICO_USB_NCM_LWIPOPTS_EXTRA='"ntp_lwipopts.h"' ...
 *
 * which the example's CMakeLists.txt does. Everything about the USB link
 * itself stays in lib_pico_usb/lwip/lwipopts.h, which is the authority on
 * it; this file adds only what the SNTP application needs and must not
 * contradict it.
 */

#ifndef NCM_NTP_LWIPOPTS_H
#define NCM_NTP_LWIPOPTS_H

#include <stdint.h>

/* Declared here because lwipopts.h is what sntp.c sees before it expands
 * the two macros below, and an implicit declaration of either would be a
 * warning at best and the wrong calling convention at worst. They are
 * defined in main.c. */
void sntp_set_system_time_us(uint32_t sec, uint32_t us);
void sntp_get_system_time_us(uint32_t *sec, uint32_t *us);

/* SNTP keeps one lwIP timeout of its own for the poll interval, and the
 * default count has no room for it. Without this the first sys_timeout()
 * SNTP asks for fails and it never polls again - silently, because a
 * failed timeout is not an error anything prints. */
#define MEMP_NUM_SYS_TIMEOUT        (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 1)

/* Where to ask. Both routes are enabled, in this order:
 *
 *   1. the DHCP lease, through option 42. This is the point of the whole
 *      phase: a device that is told where to ask by the same server that
 *      gave it an address, with nothing compiled in and nothing configured.
 *
 *   2. SNTP_SERVER_ADDRESS, resolved by DNS, for a lease that carries no
 *      option 42 - which is most home routers.
 *
 * The library leaves option 42 off, since only SNTP defines the handler
 * lwIP calls for it; it is turned on here. */
#undef LWIP_DHCP_GET_NTP_SRV
#define LWIP_DHCP_GET_NTP_SRV       PICO_USB_NCM_LWIP_IS_DHCP_CLIENT

#define SNTP_MAX_SERVERS            LWIP_DHCP_MAX_NTP_SERVERS
#define SNTP_GET_SERVERS_FROM_DHCP  LWIP_DHCP_GET_NTP_SRV
#define SNTP_SERVER_DNS             1

#ifndef SNTP_SERVER_ADDRESS
#define SNTP_SERVER_ADDRESS         "pool.ntp.org"
#endif

/* Check that a reply came from the server that was asked, and that its
 * originate timestamp matches what was sent. 2 is both checks; it is worth
 * having on a bridged link, where anything on the network can send the
 * device a UDP datagram from port 123. */
#define SNTP_CHECK_RESPONSE         2

/* Compensating for the round trip halves the error, and needs a clock that
 * can represent the correction. The RP2040's always-on timer is the RTC,
 * whose resolution is one second, so there is nothing for the correction to
 * land in and it is turned off there; the RP2350's POWMAN timer counts
 * milliseconds and keeps it. The example's CMakeLists.txt sets
 * DISABLE_SNTP_COMP_ROUNDTRIP from the chip. */
#ifdef DISABLE_SNTP_COMP_ROUNDTRIP
#define SNTP_COMP_ROUNDTRIP         0
#else
#define SNTP_COMP_ROUNDTRIP         1
#endif

/* A random delay before the first request, so that a rack of these boards
 * coming up together does not arrive at the server as one burst. Five
 * seconds at most, which is nothing against how long the host takes to
 * bring the interface up anyway. */
#define SNTP_STARTUP_DELAY          1
#define SNTP_STARTUP_DELAY_FUNC     (LWIP_RAND() % 5000)

/* An hour between updates, backing off on failure rather than hammering a
 * public server that is not answering. These are lwIP's own recommended
 * figures and the pool's usage policy asks for no less. */
#define SNTP_UPDATE_DELAY           3600000
#define SNTP_RECV_TIMEOUT           15000
#define SNTP_RETRY_TIMEOUT          SNTP_RECV_TIMEOUT
#define SNTP_RETRY_TIMEOUT_MAX      (SNTP_RETRY_TIMEOUT * 10)
#define SNTP_RETRY_TIMEOUT_EXP      1
#define SNTP_MONITOR_SERVER_REACHABILITY 1

/* The two hooks into the always-on timer, declared above */
#define SNTP_GET_SYSTEM_TIME(sec, us)       sntp_get_system_time_us(&(sec), &(us))
#define SNTP_SET_SYSTEM_TIME_US(sec, us)    sntp_set_system_time_us(sec, us)

#endif /* NCM_NTP_LWIPOPTS_H */
