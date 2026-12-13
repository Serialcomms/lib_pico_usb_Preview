/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ssh_server's additions to lib_pico_usb/lwip/lwipopts.h, reached through
 * PICO_USB_NCM_LWIPOPTS_EXTRA.
 */

#ifndef SSH_SERVER_LWIPOPTS_H
#define SSH_SERVER_LWIPOPTS_H

/* The listener, one connection, and one more being refused while it lasts,
 * besides the TIME_WAIT a closed session leaves */
#undef MEMP_NUM_TCP_PCB
#define MEMP_NUM_TCP_PCB            6

#if SSH_SERVER_MDNS
/* mDNS: multicast membership, the responder's timers, one service */
#undef LWIP_IGMP
#define LWIP_IGMP                   1
#define LWIP_MDNS_RESPONDER         1
#define LWIP_NUM_NETIF_CLIENT_DATA  1
#define MDNS_MAX_SERVICES           1
#define MEMP_NUM_SYS_TIMEOUT        (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 3)
#endif

#endif /* SSH_SERVER_LWIPOPTS_H */
