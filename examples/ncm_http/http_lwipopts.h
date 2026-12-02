/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The lwIP settings for examples/ncm_http, reached through the library's
 * lwipopts.h rather than replacing it:
 *
 *   cmake -DPICO_USB_NCM_LWIPOPTS_EXTRA='"http_lwipopts.h"' ...
 *
 * which the example's CMakeLists.txt does. Everything about the USB link
 * itself stays in lib_pico_usb/lwip/lwipopts.h, which is the authority on
 * it.
 *
 *
 * HOW TO DISAGREE WITH THE LIBRARY, AND WHEN
 *
 * This file is included at the end of the library's lwipopts.h, with every
 * one of its values already defined. So raising one of them means #undef
 * first - a plain redefinition is a compiler warning, deliberately, because
 * the library's file is the authority on the link and an application
 * disagreeing with it should have to say so out loud.
 *
 * Four of the library's numbers are raised below and three that look as
 * though they should be are not. The ones left alone are as much of a
 * decision as the ones changed, so they are listed too, with the reason.
 *
 * The figures come from what a page actually costs:
 *
 *   the page                 about 2.5 KB of HTML
 *   a browser's request      500 to 800 bytes, one or two segments
 *   sockets per page load    two or three (the page, /favicon.ico, and
 *                            often a speculative third)
 *
 * which is more traffic than ncm_ntp's few datagrams an hour, and still
 * nothing like a file transfer. Anybody tempted to raise these further
 * should read the throughput notes at the foot of the library's lwipopts.h
 * and raise one thing at a time.
 */

#ifndef NCM_HTTP_LWIPOPTS_H
#define NCM_HTTP_LWIPOPTS_H

#include <stdint.h>

/* ------------------------------------------------------------------------- */
/* TCP, for several short connections at once                                */
/* ------------------------------------------------------------------------- */

/*
 * Connections. The library's four was written for "a console session, a
 * second one looking at the counters, and two closing down in TIME_WAIT",
 * which a browser exceeds on its own: HTTP_MAX_CONNECTIONS of this
 * example's slots may be open at once and each of them leaves a pcb in
 * TIME_WAIT when it closes, so the live and the closing overlap.
 *
 * Eight active and eight in TIME_WAIT. A pcb is about 200 bytes, so this
 * is some 3 KB of pools in exchange for a server that does not refuse the
 * second page load - and a refused connection on a page that reloads
 * itself would look like the device having died rather than like a limit.
 */
#undef MEMP_NUM_TCP_PCB
#define MEMP_NUM_TCP_PCB            8

#undef MEMP_NUM_TCP_PCB_TIME_WAIT
#define MEMP_NUM_TCP_PCB_TIME_WAIT  8

/* Segments in flight across all of those. Two segments of window each way
 * on several connections at once, with room for a retransmission; sixteen
 * covered two connections and is the first thing to run dry when three
 * pages go out together, which shows up as tcp_write() returning ERR_MEM
 * and the http write retry counter climbing rather than as a failure. */
#undef MEMP_NUM_TCP_SEG
#define MEMP_NUM_TCP_SEG            24

/*
 * The heap, which is where tcp_write()'s copy of the page comes from.
 *
 * The example writes with TCP_WRITE_FLAG_COPY - see the note in
 * pump_response() for why, and docs/DESIGN.md on buffer ownership - so
 * every byte queued for sending is also a byte of MEM_SIZE. The worst case
 * is every connection slot with a full send window outstanding:
 *
 *   HTTP_MAX_CONNECTIONS * TCP_SND_BUF = 3 * 2920 = 8.8 KB
 *
 * against the library's 10 KB, which also has to serve ARP and the DHCP
 * client's messages. That is not a margin, it is an arrival time. 16 KB
 * leaves 7 KB for everything else and still costs less than the 12 KB that
 * doubling the pbuf pool would.
 */
#undef MEM_SIZE
#define MEM_SIZE                    (16 * 1024)

/* ------------------------------------------------------------------------- */
/* What is deliberately left as the library has it                           */
/* ------------------------------------------------------------------------- */

/*
 * TCP_SND_BUF stays at two segments (2920 bytes).
 *
 * The page is about 2.5 KB, so it very nearly fits in one send window
 * already and raising this to four segments would buy a few hundred bytes
 * of a single page at a cost of 2.9 KB more of MEM_SIZE per connection.
 * What it would also do is hide the multi-write path: with a window bigger
 * than any page, tcp_write() always takes everything in one call and the
 * sent callback is never what carries the rest of the response out. That
 * path has to work - a page that grows by a few rows would need it - so it
 * is better exercised than avoided. HTTP_WRITE_CHUNK_MAX in main.c forces
 * it on demand.
 *
 * Note that TCP_SND_QUEUELEN follows TCP_SND_BUF without being named here:
 * the library defines it as an expression over TCP_SND_BUF, and a macro
 * expands where it is used rather than where it is written, so changing
 * TCP_SND_BUF would change it too. Mentioned because that is the kind of
 * thing that surprises somebody later.
 *
 * TCP_WND stays at two segments. It is the receive window, and what this
 * device receives is a browser's request headers - under a kilobyte, once
 * per connection. A larger window would reserve pbufs against traffic
 * that does not exist.
 *
 * PBUF_POOL_SIZE stays at the sixteen the library already uses in
 * DHCP_CLIENT mode. Received frames are what it holds, and this example
 * receives little; the sixteen are there for a bridged link's broadcast
 * traffic, which is unchanged by anything here. usb_ncm_lwip_frames_dropped()
 * is the counter that would ask for more, and it is on the page.
 */

/* ------------------------------------------------------------------------- */
/* Timeouts                                                                  */
/* ------------------------------------------------------------------------- */

/* SNTP keeps one lwIP timeout of its own for the poll interval, and the
 * default count has no room for it. Without this the first sys_timeout()
 * SNTP asks for fails and it never polls again - silently, because a
 * failed timeout is not an error anything prints.
 *
 * mDNS wants two more. lwIP's own count (LWIP_NUM_SYS_TIMEOUT_INTERNAL in
 * opt.h) adds one for IGMP when that is enabled, but it does not know about
 * the responder: mdns.c arms one mdns_probe_and_announce per interface and
 * one mdns_handle_tc_question per truncated query. Both fail the same silent
 * way as SNTP's would. */
#if HTTP_MDNS
#define MEMP_NUM_SYS_TIMEOUT        (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 3)
#else
#define MEMP_NUM_SYS_TIMEOUT        (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 1)
#endif

/* ------------------------------------------------------------------------- */

/* mDNS, so the page can be reached by name instead of by address.
 *
 * All of it is behind HTTP_MDNS, which CMakeLists.txt sets from
 * HTTP_MDNS_NAME. An empty name has to leave IGMP and the responder out of
 * the build and not merely stop calling them: guarding main.c alone still
 * compiled and linked both, and cost 1,736 bytes of flash to do nothing.
 *
 * This is the one example that wants it. Finding the device's address
 * otherwise means reading it off the serial console or digging a lease out
 * of the host - and the three hosts keep their leases in three different
 * places, which docs/HOST_SETUP.md has to document one platform at a time.
 * A name works the same on all three: Bonjour is native on macOS, Windows
 * has had mDNS since Windows 10, and Linux has avahi.
 *
 * IGMP is not optional here. lwIP's mdns.c refuses to compile without it -
 * "If you want to use MDNS with IPv4, you have to define LWIP_IGMP=1" -
 * because the responder joins 224.0.0.251. It also needs the interface to
 * carry NETIF_FLAG_IGMP, which the library adds whenever LWIP_IGMP is on;
 * see the note beside it in usb_ncm_lwip.c.
 *
 * The cost is IGMP's code, one UDP PCB out of MEMP_NUM_UDP_PCB (4, with
 * DHCP and SNTP holding one each, so there is room), and the two timeouts
 * above. None of it reaches the library's defaults or any other example:
 * examples/ncm_ntp stays as small as it was.
 *
 * The #undef is the mechanism the library asks for. lwipopts.h sets
 * LWIP_IGMP to 0 and says that an application disagreeing with it "should
 * have to say so by undefining first", so that a disagreement is deliberate
 * rather than a redefinition warning nobody reads. This is a real
 * disagreement: the library is right that a device sending a few datagrams
 * an hour has no use for multicast, and wrong for this one. */
#if HTTP_MDNS

#undef LWIP_IGMP
#define LWIP_IGMP                   1
#define LWIP_MDNS_RESPONDER         1

/* The responder keeps its per-interface state in lwIP's netif client data,
 * and the default count is zero. Without this netif_alloc_client_data_id()
 * is not even declared, so mdns.c compiles with an implicit declaration
 * warning and then fails to link - which is at least a loud failure, unlike
 * the two silent ones above. */
#define LWIP_NUM_NETIF_CLIENT_DATA  1

/* One service record, _http._tcp, which is what makes the device appear in
 * Finder's Network list and in a Bonjour browser rather than merely
 * answering to its name. */
#define MDNS_MAX_SERVICES           1

#endif /* HTTP_MDNS */

/* ------------------------------------------------------------------------- */
/* SNTP, so that the clock on the page means something                       */
/* ------------------------------------------------------------------------- */

/* Declared here because lwipopts.h is what sntp.c sees before it expands
 * the two macros below, and an implicit declaration of either would be a
 * warning at best and the wrong calling convention at worst. They are
 * defined in main.c. */
void sntp_set_system_time_us(uint32_t sec, uint32_t us);
void sntp_get_system_time_us(uint32_t *sec, uint32_t *us);

/* Where to ask. Both routes are enabled, in this order:
 *
 *   1. the DHCP lease, through option 42: a device that is told where to
 *      ask by the same server that gave it an address.
 *
 *   2. SNTP_SERVER_ADDRESS, resolved by DNS, for a lease that carries no
 *      option 42 - which is most home routers and every Windows ICS.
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

#endif /* NCM_HTTP_LWIPOPTS_H */
