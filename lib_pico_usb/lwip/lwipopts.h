/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * lwIP configuration for CDC-NCM on the RP2040 and RP2350. Every option set
 * here is deliberate; anything absent is lwIP's default on purpose.
 *
 * On the include path with pico_usb_ncm_lwip. To substitute another, put its
 * directory first:
 *
 *   target_include_directories(my_app BEFORE PRIVATE my_lwip_config)
 *
 * To add options without replacing this file, see PICO_USB_NCM_LWIPOPTS_EXTRA
 * at the end.
 *
 * THE LINK. Full-speed USB bulk, one peer, no router. The bus ceiling is
 * 9728 kbit/s; the measured round trip is 5.35 ms, set by USB frame
 * scheduling and host turnaround, not wire time. The defaults favour RAM;
 * the end of the file lists what to raise for throughput.
 *
 * RAM, ROUGHLY (static-address build):
 *
 *   PBUF_POOL_SIZE * PBUF_POOL_BUFSIZE    8 * 1536   12.3 KB
 *   MEM_SIZE                                         10.0 KB
 *   pools: TCP and UDP PCBs, segments, timeouts       ~2 KB
 *   netif, ARP table, miscellaneous                   ~1 KB
 *
 * plus the NCM driver's own 6 KB of NTB buffers and transmit queue.
 */

#ifndef LWIPOPTS_H
#define LWIPOPTS_H

/* For the addressing mode, which decides whether DHCP and DNS are built.
 * Defines no lwIP symbols. */
#include "pico_usb/usb_config.h"

#define PICO_USB_NCM_LWIP_IS_DHCP_CLIENT \
    (PICO_USB_NCM_LWIP_ADDRESSING == PICO_USB_NCM_LWIP_ADDRESSING_DHCP_CLIENT)

/* ------------------------------------------------------------------------- */
/* No operating system                                                       */
/* ------------------------------------------------------------------------- */

/* lwIP runs from the application's main loop. It has no locking, so every
 * call must come from that one context and never from an interrupt. */
#define NO_SYS                      1

/* Need threads; only the raw API is available */
#define LWIP_NETCONN                0
#define LWIP_SOCKET                 0

#define SYS_LIGHTWEIGHT_PROT        0

/* ------------------------------------------------------------------------- */
/* Memory                                                                    */
/* ------------------------------------------------------------------------- */

/* lwIP's pools rather than malloc: bounded and unfragmented */
#define MEM_LIBC_MALLOC             0
#define MEMP_MEM_MALLOC             0

/* 4 on Cortex-M. The host tests run the same lwIP on x86-64, where pointers
 * need 8. */
#if defined(PICO_USB_HOST_TEST)
#define MEM_ALIGNMENT               8
#else
#define MEM_ALIGNMENT               4
#endif

/* Heap for PBUF_RAM: tcp_write() copies and outgoing UDP and ICMP. Too small
 * shows as tcp_write() returning ERR_MEM under load. Holds a full
 * TCP_SND_BUF with room to spare. */
#define MEM_SIZE                    (10 * 1024)

/* One pbuf per received frame, never a chain: BUFSIZE exceeds a frame.
 * SIZE is how many frames the stack may hold at once (receive path, ARP
 * queue, retransmission); usb_ncm_lwip_frames_dropped() rising means raise
 * it. Doubled for DHCP_CLIENT, where a shared or bridged network's broadcast
 * and multicast traffic arrive too. */
#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
#define PBUF_POOL_SIZE              16
#else
#define PBUF_POOL_SIZE              8
#endif
#define PBUF_POOL_BUFSIZE           1536

/* Ethernet header room, 14 rounded up to the alignment */
#define PBUF_LINK_HLEN              16

#define PBUF_LINK_ENCAPSULATION_HLEN 0

/* PBUF_ROM / PBUF_REF headers; little used */
#define MEMP_NUM_PBUF               8

/* ------------------------------------------------------------------------- */
/* Protocols                                                                 */
/* ------------------------------------------------------------------------- */

#define LWIP_IPV4                   1

/* Roughly doubles RAM and code for nothing this link needs */
#define LWIP_IPV6                   0

#define LWIP_ARP                    1
#define LWIP_ETHERNET               1
#define LWIP_ICMP                   1
#define LWIP_TCP                    1
#define LWIP_UDP                    1

/* DHCP client in DHCP_CLIENT mode only */
#define LWIP_DHCP                   PICO_USB_NCM_LWIP_IS_DHCP_CLIENT

/* NTP servers from DHCP option 42: off, because lwIP then calls
 * dhcp_set_ntp_servers(), which only an SNTP client defines. An application
 * with SNTP turns it on in its PICO_USB_NCM_LWIPOPTS_EXTRA header
 * (examples/ncm_ntp). */
#define LWIP_DHCP_GET_NTP_SRV       0
#define LWIP_DHCP_MAX_NTP_SERVERS   2

/* No 169.254 fallback when DHCP fails: on a bridged network it reaches
 * nothing and looks like success. "No lease" is easier to diagnose. */
#define LWIP_AUTOIP                 0

/* Name lookup, with servers from the lease, in DHCP_CLIENT mode only */
#define LWIP_DNS                    PICO_USB_NCM_LWIP_IS_DHCP_CLIENT

#define LWIP_RAW                    0

/* Off by default; examples/ncm_http turns it on for mDNS */
#define LWIP_IGMP                   0

/* No fragmentation or reassembly: one 1500-byte link, nothing in between.
 * Reassembly would hold pool pbufs for seconds against a case that does not
 * occur. TCP clamps to TCP_MSS regardless. */
#define IP_REASSEMBLY               0
#define IP_FRAG                     0

/* ------------------------------------------------------------------------- */
/* TCP                                                                       */
/* ------------------------------------------------------------------------- */

/* 1500 less 20 IPv4 and 20 TCP header */
#define TCP_MSS                     1460

/* Receive window: two segments, the RAM-minimal choice. With the 5.35 ms
 * round trip this caps bulk receive at about 4,368 kbit/s, against 6,544 at
 * eight segments, where the knee is. Keep TCP_WND / TCP_MSS well under
 * PBUF_POOL_SIZE, or the window advertises space the pool cannot hold;
 * examples/ncm_iperf raises both. */
#define TCP_WND                     (2 * TCP_MSS)

/* Unacknowledged outgoing data, from MEM_SIZE. Raise with TCP_WND. */
#define TCP_SND_BUF                 (2 * TCP_MSS)

/* lwIP's recommended relation, so it follows TCP_SND_BUF */
#define TCP_SND_QUEUELEN            ((4 * TCP_SND_BUF) / TCP_MSS)

#define MEMP_NUM_TCP_SEG            16

#define MEMP_NUM_TCP_PCB            4
#define MEMP_NUM_TCP_PCB_LISTEN     2
#define MEMP_NUM_TCP_PCB_TIME_WAIT  4

/* Available, off unless a connection enables it: an idle console may
 * legitimately sit for hours */
#define LWIP_TCP_KEEPALIVE          1

/* ------------------------------------------------------------------------- */
/* UDP                                                                       */
/* ------------------------------------------------------------------------- */

/* DHCP, DNS, SNTP and whatever the application adds */
#define MEMP_NUM_UDP_PCB            4

/* ------------------------------------------------------------------------- */
/* ARP                                                                       */
/* ------------------------------------------------------------------------- */

#define ARP_TABLE_SIZE              4

/* Hold a packet while its address resolves rather than drop it */
#define ARP_QUEUEING                1

/* ------------------------------------------------------------------------- */
/* netif                                                                     */
/* ------------------------------------------------------------------------- */

/* Driven from the NCM data interface state (usb_ncm_lwip.c) */
#define LWIP_NETIF_LINK_CALLBACK    1
#define LWIP_NETIF_STATUS_CALLBACK  1

/* Sent in DHCP requests */
#define LWIP_NETIF_HOSTNAME         1

#define LWIP_NETIF_TX_SINGLE_PBUF   0

/* ------------------------------------------------------------------------- */
/* Checksums                                                                 */
/* ------------------------------------------------------------------------- */

/* All in software, all checked. The USB CRC covers the transfer, not the IP
 * packet inside it. */
#define CHECKSUM_GEN_IP             1
#define CHECKSUM_GEN_UDP            1
#define CHECKSUM_GEN_TCP            1
#define CHECKSUM_GEN_ICMP           1
#define CHECKSUM_CHECK_IP           1
#define CHECKSUM_CHECK_UDP          1
#define CHECKSUM_CHECK_TCP          1
#define CHECKSUM_CHECK_ICMP         1

/* ------------------------------------------------------------------------- */
/* Diagnostics                                                               */
/* ------------------------------------------------------------------------- */

/* A few hundred bytes of RAM; they tell a stall from an empty pool */
#define LWIP_STATS                  1
#define LWIP_STATS_DISPLAY          0
#define MEM_STATS                   1
#define MEMP_STATS                  1
#define LINK_STATS                  1

/* Prints from inside the stack, in the main loop the network depends on.
 * Enable one area at a time (TCP_DEBUG, ETHARP_DEBUG...). */
#define LWIP_DEBUG                  0

/* On: frames start as host-supplied NTBs */
#ifndef LWIP_NOASSERT
#define LWIP_NOASSERT               0
#endif

/* ------------------------------------------------------------------------- */
/* Raising the numbers for throughput                                        */
/* ------------------------------------------------------------------------- */

/*
 * One at a time, measuring in between:
 *
 *   1. PICO_USB_NCM_NTB_IN_SIZE 8192, PICO_USB_NCM_NTB_OUT_SIZE 4096 and
 *      PICO_USB_NCM_TX_QUEUE_SIZE 8192 (usb_config.h).
 *   2. TCP_WND and TCP_SND_BUF to eight segments, with PBUF_POOL_SIZE and
 *      MEM_SIZE to match.
 *   3. PICO_USB_NCM_LWIP_FRAMES_PER_POLL upwards: no RAM, longer loop passes.
 *
 * Anything that blocks the main loop outweighs all of these.
 */

/* ------------------------------------------------------------------------- */
/* Application additions                                                     */
/* ------------------------------------------------------------------------- */

/* Define PICO_USB_NCM_LWIPOPTS_EXTRA as a quoted header name to include it
 * here, after everything above:
 *
 *   target_compile_definitions(my_app PRIVATE
 *       PICO_USB_NCM_LWIPOPTS_EXTRA="my_lwipopts_extra.h")
 *
 * Redefining an option set above warns; #undef it first. */
#ifdef PICO_USB_NCM_LWIPOPTS_EXTRA
#include PICO_USB_NCM_LWIPOPTS_EXTRA
#endif

#endif /* LWIPOPTS_H */
