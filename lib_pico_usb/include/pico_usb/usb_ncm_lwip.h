/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * lwIP over the CDC-NCM frame API. A separate target (pico_usb_ncm_lwip), so
 * an application that only wants frames links none of lwIP.
 *
 *   static usb_ncm_t net;
 *
 *   usb_ncm_init(&net, NULL);
 *   usb_ncm_lwip_init(&net, &lwip_config);     // installs its own callbacks
 *   usb_device_init(&device_config);
 *
 *   while (true) {
 *       usb_ncm_lwip_poll();                   // frames in, lwIP timers
 *       ...
 *   }
 *
 * ONE CONTEXT. lwIP is built with NO_SYS=1 and has no locking, so every call
 * into it must come from the main loop, never an interrupt. The NCM
 * frame_received callback runs in the interrupt, so usb_ncm_lwip_init()
 * clears it; use claim_frame to inspect frames. A busy main loop costs
 * latency, not frames (the host is NAKed), but anything that blocks it
 * stalls the network.
 *
 * DISPATCH. Every received frame goes to claim_frame first; only what it does
 * not claim reaches lwIP. Non-IP protocols such as DECnet and LAT can then be
 * handled by the application, and with no_netif set everything is claimed
 * and lwIP is never started. Frames are passed as received: framing and
 * source address untouched.
 *
 * One interface, netif and claim callback per device; state is static.
 *
 * lwIP is an SDK submodule. If CMake reports it missing:
 *
 *   git -C $PICO_SDK_PATH submodule update --init lib/lwip
 */

#ifndef PICO_USB_NCM_LWIP_H
#define PICO_USB_NCM_LWIP_H

#include <stdint.h>
#include <stdbool.h>

#include "pico_usb/usb_ncm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* So that callers using only init and poll need no lwIP header */
struct netif;

#define USB_NCM_LWIP_IP_ADDRESS_BYTES   4

/* Called from usb_ncm_lwip_poll() with each received frame, from the
 * destination address on, before lwIP sees it. Return true to keep it from
 * lwIP. frame is valid only during the call. */
typedef bool (*usb_ncm_lwip_claim_t)(const uint8_t *frame, uint16_t len, void *context);

typedef struct {
    /* The address fields are used with PICO_USB_NCM_LWIP_ADDRESSING STATIC
     * only; with DHCP_CLIENT the lease sets all three. Required unless
     * no_netif is set. */
    uint8_t address[USB_NCM_LWIP_IP_ADDRESS_BYTES];

    /* All zero: 255.255.255.0 */
    uint8_t netmask[USB_NCM_LWIP_IP_ADDRESS_BYTES];

    /* All zero: no gateway */
    uint8_t gateway[USB_NCM_LWIP_IP_ADDRESS_BYTES];

    /* Sent in DHCP requests; may be NULL */
    const char *hostname;

    /* Offered every received frame before lwIP. May be NULL. */
    usb_ncm_lwip_claim_t claim_frame;
    void *claim_context;

    /* The host enabled (true) or disabled (false) the data interface.
     * Called from usb_ncm_lwip_poll(), not the interrupt. */
    void (*link_changed)(bool up, void *context);
    void *link_context;

    /* DHCP_CLIENT only: called from usb_ncm_lwip_poll() each time the
     * address changes to a non-zero one, i.e. once per lease. Read the
     * address, gateway and DNS servers from the netif. Losing a lease is not
     * reported; link_changed covers the link going. May be NULL. */
    void (*dhcp_bound)(const struct netif *netif, void *context);
    void *dhcp_context;

    /* No netif: every frame goes to claim_frame and lwIP is never started.
     * For a raw bridge where the guest owns the addresses. */
    bool no_netif;
} usb_ncm_lwip_config_t;

/* After usb_ncm_init(), before usb_device_init(). Installs its own NCM
 * callbacks: do not call usb_ncm_set_callbacks() afterwards; use
 * claim_frame and link_changed. NULL config discards every frame (tests
 * only). */
void usb_ncm_lwip_init(usb_ncm_t *ncm, const usb_ncm_lwip_config_t *config);

/* Every pass of the main loop: up to PICO_USB_NCM_LWIP_FRAMES_PER_POLL
 * frames in, link changes, lwIP timers. Ignored if called from inside
 * itself. */
void usb_ncm_lwip_poll(void);

/* True while usb_ncm_lwip_poll() is running: code reached from an lwIP
 * callback can tell it is inside lwIP */
bool usb_ncm_lwip_in_poll(void);

/* For lwIP's own API. NULL before init and with no_netif. */
struct netif *usb_ncm_lwip_netif(void);

/* The interface this layer was given, or NULL before usb_ncm_lwip_init() */
usb_ncm_t *usb_ncm_lwip_interface(void);

/* usb_ncm_data_enabled(), as applied to lwIP: one poll behind */
bool usb_ncm_lwip_link_up(void);

/* Main loop only */
void usb_ncm_lwip_set_claim(usb_ncm_lwip_claim_t claim, void *context);

/* IPv6 frames discarded before reaching lwIP (PICO_USB_NCM_LWIP_DROP_IPV6) */
uint32_t usb_ncm_lwip_frames_ipv6_discarded(void);

/* DHCP discovery restarts after the first start
 * (PICO_USB_NCM_LWIP_DHCP_RESTART_MS). A high count means the host's server
 * was slow to start. */
uint32_t usb_ncm_lwip_dhcp_restarts(void);

/* Diagnostic, with PICO_USB_NCM_LWIP_WATCH_LINK set: whether the host has
 * bridged the link, shown by frames from more than one other address or by
 * another DHCP server. With it unset, watching is false and the rest means
 * nothing. */
typedef struct {
    bool watching;
    bool other_peer_seen;
    bool other_dhcp_server_seen;
    uint8_t other_peer_mac[6];
} usb_ncm_lwip_link_watch_t;

void usb_ncm_lwip_get_link_watch(usb_ncm_lwip_link_watch_t *watch);

/* --- counters, for a status line --- */

/* Frames the claim callback took */
uint32_t usb_ncm_lwip_frames_claimed(void);

/* Frames handed to lwIP as pbufs */
uint32_t usb_ncm_lwip_frames_to_stack(void);

/* Frames that went nowhere: no pbuf, lwIP refused, or no netif. Rising under
 * load: raise PBUF_POOL_SIZE. */
uint32_t usb_ncm_lwip_frames_dropped(void);

/* Frames usb_ncm_write_frame() refused, usually a full queue. TCP
 * retransmits; ARP and UDP do not. */
uint32_t usb_ncm_lwip_transmit_refused(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_NCM_LWIP_H */
