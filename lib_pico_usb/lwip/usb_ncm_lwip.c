/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * lwIP netif glue over the CDC/NCM frame API, with the dispatch point that
 * keeps a frame bridge possible. See include/pico_usb/usb_ncm_lwip.h for
 * what this is for and the one-context rule that shapes it; this file is
 * the how.
 *
 * Four things happen here, and they are kept apart on purpose:
 *
 *   dispatch       every frame read from the interface is offered to the
 *                  application's claim callback, and only what it leaves
 *                  goes to lwIP. Nothing above this point knows about IP.
 *   receive        a claimed frame is handed over as bytes; an unclaimed
 *                  one is copied into a pbuf and pushed into the netif.
 *   transmit       netif->linkoutput flattens the pbuf chain and calls
 *                  usb_ncm_write_frame().
 *   link state     the NCM data-interface callback records the change in
 *                  the interrupt; the poll function applies it to lwIP.
 *
 * That last split is the one worth noticing. The data_interface_enabled
 * callback runs in the USB interrupt, and netif_set_link_up() is a call
 * into lwIP, which under NO_SYS=1 may only be called from one context. So
 * the callback sets a flag and usb_ncm_lwip_poll() does the work, which is
 * the same main loop every other call into lwIP comes from.
 */

#include <string.h>

#include "pico_usb/usb_ncm_lwip.h"

#include "lwip/init.h"
#include "lwip/dhcp.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/timeouts.h"
#include "lwip/sys.h"
#include "lwip/etharp.h"
#include "netif/ethernet.h"

#if defined(PICO_USB_HOST_TEST)
#include "usb_host_mock.h"
#else
#include "pico/time.h"
#endif

/* lwIP's netif->mtu is the largest IP packet it may put on the link, which
 * is the Ethernet frame size less the 14-byte header. PICO_USB_NCM_MTU is
 * the frame, header included, so the two differ by exactly that header and
 * confusing them is how a stack ends up emitting frames the driver
 * refuses. */
#define LWIP_NETIF_MTU              (PICO_USB_NCM_MTU - SIZEOF_ETH_HDR)

/* The interface name lwIP shows in its own logs; two characters, no NUL */
#define LWIP_NETIF_NAME_0           'n'
#define LWIP_NETIF_NAME_1           'c'

#define DEFAULT_NETMASK_OCTET       255

/* Diagnostic: report whether the host has bridged the link to a real
 * network (usb_ncm_lwip_get_link_watch()). Nothing acts on it. */
#ifndef PICO_USB_NCM_LWIP_WATCH_LINK
#define PICO_USB_NCM_LWIP_WATCH_LINK        0
#endif

/* Spelled out here rather than taken from lwIP's protocol headers, so that
 * this walk works whatever the stack is configured to compile in */
#define IP_PROTOCOL_UDP             17
#define DHCP_PORT_SERVER            67

static struct {
    usb_ncm_t *ncm;

    usb_ncm_lwip_claim_t claim_frame;
    void *claim_context;

    void (*link_changed)(bool up, void *context);
    void *link_context;

    struct netif netif;
    bool netif_added;

    /* Set by the interrupt in the NCM callback, read and cleared by the
     * poll function. A flag plus the state rather than a queue of events:
     * only the latest state matters, and lwIP is told the difference. */
    volatile bool link_pending;
    volatile bool link_state;
    bool link_applied;

    /* One frame at a time, in thread context only, so one buffer each way
     * is enough and neither has to be allocated.
     *
     * Receive copies into this and then into a pbuf, rather than reading
     * straight into a pbuf's payload, so that a claimed frame costs no pbuf
     * at all. That is what keeps a bridge claiming every frame off the pbuf
     * pool entirely - it is the frames lwIP actually wants that pay for
     * lwIP's memory. The extra copy is cheap against a full-speed bus;
     * zero-copy is possible and is not a first step. */
    uint8_t rx_frame[PICO_USB_NCM_MTU];
    uint8_t tx_frame[PICO_USB_NCM_MTU];

    uint32_t frames_claimed;
    uint32_t frames_to_stack;
    uint32_t frames_dropped;
    uint32_t frames_ipv6_discarded;
    uint32_t transmit_refused;

#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
    uint32_t dhcp_started_ms;       /* when discovery last began */
    bool dhcp_started_ms_valid;     /* ... and whether that is meaningful */
    uint32_t dhcp_restarts;         /* restarts this link, excluding the first */
#endif

#if PICO_USB_NCM_LWIP_WATCH_LINK
    uint8_t peer_mac[USB_NCM_MAC_ADDRESS_BYTES];
    uint8_t other_peer_mac[USB_NCM_MAC_ADDRESS_BYTES];
    bool peer_known;
    bool other_peer_seen;
    bool other_dhcp_server_seen;
#endif

#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
    void (*dhcp_bound)(const struct netif *netif, void *context);
    void *dhcp_context;

    /* The last address reported, so that the callback fires on a change
     * rather than on every poll. Zero while there is no lease. */
    uint32_t reported_address;
#endif
} state;

/* ------------------------------------------------------------------------- */
/* lwIP's NO_SYS requirements                                                */
/* ------------------------------------------------------------------------- */

#if PICO_USB_NCM_LWIP_PROVIDE_SYS_NOW

/* The one thing lwIP asks a NO_SYS=1 port for: milliseconds since boot, of
 * any origin, so long as it advances. sys_check_timeouts() compares it
 * against itself and nothing else.
 *
 * u32_t rather than uint32_t, and the prototype from lwip/sys.h rather than
 * one written here, so that a mismatch with the lwIP being built against is
 * a compile error rather than a linker surprise. */
u32_t sys_now(void) {
#if defined(PICO_USB_HOST_TEST)
    return usb_time_us() / 1000;
#else
    return to_ms_since_boot(get_absolute_time());
#endif
}

#endif /* PICO_USB_NCM_LWIP_PROVIDE_SYS_NOW */

/* ------------------------------------------------------------------------- */
/* Addresses                                                                 */
/* ------------------------------------------------------------------------- */

/* Only the configured-address modes need these; in DHCP_CLIENT mode the
 * lease supplies all three and the configuration fields are unused. */
#if !PICO_USB_NCM_LWIP_IS_DHCP_CLIENT

static bool address_is_unset(const uint8_t *address) {
    for (uint8_t i = 0; i < USB_NCM_LWIP_IP_ADDRESS_BYTES; i++) {
        if (address[i] != 0) {
            return false;
        }
    }

    return true;
}

static void address_to_ip4(const uint8_t *address, ip4_addr_t *out) {
    IP4_ADDR(out, address[0], address[1], address[2], address[3]);
}

#endif /* !PICO_USB_NCM_LWIP_IS_DHCP_CLIENT */

/* ------------------------------------------------------------------------- */
/* Transmit                                                                  */
/* ------------------------------------------------------------------------- */

/* netif->linkoutput: lwIP hands over a complete Ethernet frame, possibly as
 * a chain of pbufs, and this puts it on the wire.
 *
 * ERR_IF rather than ERR_OK when the frame is refused, because the two
 * answers mean different things to the layer above: TCP backs off and
 * retransmits, ARP drops the queued packet and asks again. Reporting
 * success for a frame that was never queued would have TCP waiting for an
 * acknowledgement of something it never sent.
 */
static err_t netif_link_output(struct netif *netif, struct pbuf *p) {
    uint16_t copied;

    (void) netif;

    if (p->tot_len == 0 || p->tot_len > sizeof(state.tx_frame)) {
        /* Nothing lwIP can do about either, and a truncated frame is worse
         * than none. The MTU above should have prevented the long case. */
        state.transmit_refused++;
        return ERR_IF;
    }

    /* Flatten the chain: the NCM transmit queue takes one contiguous frame,
     * and copies it again on the way in. pbuf_copy_partial() returns what
     * it managed, which is a short count only if the chain is malformed. */
    copied = pbuf_copy_partial(p, state.tx_frame, p->tot_len, 0);

    if (copied != p->tot_len) {
        state.transmit_refused++;
        return ERR_IF;
    }

    if (!usb_ncm_write_frame(state.ncm, state.tx_frame, copied)) {
        state.transmit_refused++;
        return ERR_IF;
    }

    return ERR_OK;
}

/* ------------------------------------------------------------------------- */
/* Receive                                                                   */
/* ------------------------------------------------------------------------- */

/* Copy a frame into a pbuf and give it to the netif. PBUF_POOL rather than
 * PBUF_RAM so that the memory comes from a fixed pool whose size is a
 * configuration decision (PBUF_POOL_SIZE) rather than from the heap, where
 * a long-running device would have to worry about fragmentation. */
static void deliver_to_stack(const uint8_t *frame, uint16_t len) {
    struct pbuf *p = pbuf_alloc(PBUF_RAW, len, PBUF_POOL);

    if (p == NULL) {
        /* The pool is empty: the frame is dropped, which is what a real
         * network card does when its receive ring is full. Counted, because
         * this is the number that says to raise PBUF_POOL_SIZE. */
        state.frames_dropped++;
        return;
    }

    if (pbuf_take(p, frame, len) != ERR_OK) {
        state.frames_dropped++;
        pbuf_free(p);
        return;
    }

    /* netif->input is ethernet_input, set by netif_add below: it reads the
     * Ethernet header, answers ARP, and passes IP up. It takes ownership of
     * the pbuf on success and leaves it with us on failure. */
    if (state.netif.input(p, &state.netif) != ERR_OK) {
        state.frames_dropped++;
        pbuf_free(p);
        return;
    }

    state.frames_to_stack++;
}

/* ------------------------------------------------------------------------- */
/* Watching the link (diagnostic)                                            */
/* ------------------------------------------------------------------------- */

#if PICO_USB_NCM_LWIP_WATCH_LINK

/* A private NCM link carries frames from one other address, the host's. A
 * second source address, or DHCP from another server, means the host has
 * bridged the link to a real network. */
static void observe_frame(const uint8_t *frame, uint16_t len) {
    if (len < SIZEOF_ETH_HDR) {
        return;
    }

    if (!state.peer_known) {
        memcpy(state.peer_mac, frame + 6, USB_NCM_MAC_ADDRESS_BYTES);
        state.peer_known = true;
    } else if (memcmp(state.peer_mac, frame + 6, USB_NCM_MAC_ADDRESS_BYTES) != 0) {
        /* Not counted per frame: the first other address is the answer, and
         * counting every frame from it would say nothing more */
        if (!state.other_peer_seen) {
            state.other_peer_seen = true;
            memcpy(state.other_peer_mac, frame + 6, USB_NCM_MAC_ADDRESS_BYTES);
        }
    }

    /* IPv4, UDP, source port 67. Walked by hand rather than through lwIP,
     * because this has to work whatever the stack is configured to accept
     * and before anything is delivered to it. */
    if (frame[12] == 0x08 && frame[13] == 0x00 && len >= SIZEOF_ETH_HDR + 28) {
        const uint8_t *ip = frame + SIZEOF_ETH_HDR;
        uint8_t header_len = (uint8_t) ((ip[0] & 0x0F) * 4);

        if ((ip[0] >> 4) == 4 && ip[9] == IP_PROTOCOL_UDP &&
            len >= (uint16_t) (SIZEOF_ETH_HDR + header_len + 8)) {
            const uint8_t *udp = ip + header_len;

            if (((uint16_t) (udp[0] << 8) | udp[1]) == DHCP_PORT_SERVER) {
                state.other_dhcp_server_seen = true;
            }
        }
    }
}

void usb_ncm_lwip_get_link_watch(usb_ncm_lwip_link_watch_t *watch) {
    memset(watch, 0, sizeof(*watch));
    watch->watching = true;
    watch->other_peer_seen = state.other_peer_seen;
    watch->other_dhcp_server_seen = state.other_dhcp_server_seen;

    if (state.other_peer_seen) {
        memcpy(watch->other_peer_mac, state.other_peer_mac, USB_NCM_MAC_ADDRESS_BYTES);
    }
}

#else

void usb_ncm_lwip_get_link_watch(usb_ncm_lwip_link_watch_t *watch) {
    memset(watch, 0, sizeof(*watch));
}

#endif /* PICO_USB_NCM_LWIP_WATCH_LINK */

/* The dispatch point. The order is the design: the application sees every
 * frame first and may claim it, and only what is left reaches lwIP. See the
 * header for why - DECnet and LAT are not IP and never will be. */
static void dispatch_frame(const uint8_t *frame, uint16_t len) {
#if PICO_USB_NCM_LWIP_WATCH_LINK
    /* Before the claim callback, so a raw bridge claiming every frame does
     * not blind it */
    observe_frame(frame, len);
#endif

    if (state.claim_frame != NULL && state.claim_frame(frame, len, state.claim_context)) {
        state.frames_claimed++;
        return;
    }

#if PICO_USB_NCM_LWIP_DROP_IPV6
    /* After the application, which may want them, and before lwIP, which
     * cannot: LWIP_IPV6 is 0, so an IPv6 frame reaching the stack costs a
     * pbuf and a walk through ethernet_input to be dropped at the end of
     * it. Neighbour discovery and multicast listener traffic are a steady
     * third of what a host sends on a quiet private link and more than that
     * on a bridged network, so this is the cheapest saving available. */
    if (len >= SIZEOF_ETH_HDR && frame[12] == 0x86 && frame[13] == 0xDD) {
        state.frames_ipv6_discarded++;
        return;
    }
#endif

    if (!state.netif_added) {
        /* No stack registered, and the application did not want this one.
         * Counted rather than ignored, so that a bridge which is quietly
         * failing to claim what it meant to is visible in the figures. */
        state.frames_dropped++;
        return;
    }

    deliver_to_stack(frame, len);
}

/* usb_ncm_read_frame() is called even when no frame is waiting, because a
 * read that finds nothing is also what releases a packet the endpoint is
 * holding. With the USB interrupt on the other core, the interrupt can mark
 * a packet held just after the last frame was read; if nothing read again,
 * reception would stop for good. */
static void receive_frames(void) {
    for (uint8_t taken = 0; taken < PICO_USB_NCM_LWIP_FRAMES_PER_POLL; taken++) {
        bool was_available = usb_ncm_frame_available(state.ncm);
        uint16_t len = usb_ncm_read_frame(state.ncm, state.rx_frame, sizeof(state.rx_frame));

        /* Zero means either that nothing was waiting, or that the driver
         * discarded the frame rather than truncate it into the buffer -
         * which cannot happen with a buffer of PICO_USB_NCM_MTU bytes, but
         * the loop must still make progress if it ever did. */
        if (len > 0) {
            dispatch_frame(state.rx_frame, len);
        } else if (!was_available) {
            return;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Link state                                                                */
/* ------------------------------------------------------------------------- */

/* Runs in the USB interrupt. It records and returns: netif_set_link_up() is
 * a call into lwIP and belongs in the main loop with every other one. */
static void on_data_interface_enabled(usb_ncm_t *ncm, bool enabled) {
    (void) ncm;

    state.link_state = enabled;
    usb_endpoint_memory_barrier();      /* the state before the flag, for the other core */
    state.link_pending = true;
}

/* Telling lwIP the link is down matters as much as telling it the link is
 * up: with the host holding the data interface at alternate setting 0 -
 * which "ip link set down" does on Linux - nothing can leave the device,
 * and a stack that did not know would go on queueing into a void and
 * retransmitting into it. */
static void apply_link_change(void) {
    bool up;

    /* Clear the flag before reading the state, never after: a change the
     * interrupt records in between then sets the flag again and is applied
     * on the next poll, rather than being wiped out by this clear and lost
     * until the host toggles the interface once more */
    state.link_pending = false;
    usb_endpoint_memory_barrier();
    up = state.link_state;

    if (up == state.link_applied) {
        return;
    }

    state.link_applied = up;

    if (state.netif_added) {
        if (up) {
            netif_set_link_up(&state.netif);
        } else {
            netif_set_link_down(&state.netif);
        }

#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
        /* Tied to the link rather than started once, because the host takes
         * this interface down and up as a matter of course - `ifconfig
         * down`, a bridge forming, a suspend - and a lease acquired through
         * a link that has since gone is worth nothing. Starting again on
         * the way back up is also how the device notices it has been moved
         * to a different network.
         *
         * dhcp_start() may fail to allocate; nothing useful can be done
         * about that here, and the next link transition tries again. */
        if (up) {
            state.reported_address = 0;
            (void) dhcp_start(&state.netif);
            state.dhcp_started_ms = sys_now();
            state.dhcp_started_ms_valid = true;
            state.dhcp_restarts = 0;
        } else {
            dhcp_stop(&state.netif);
        }
#endif
    }

    if (state.link_changed != NULL) {
        state.link_changed(up, state.link_context);
    }
}

/* ------------------------------------------------------------------------- */
/* Interface set-up                                                          */
/* ------------------------------------------------------------------------- */

/* netif_add() calls this once to let the driver fill in the parts of the
 * interface that are its own business */
static err_t netif_driver_init(struct netif *netif) {
    netif->name[0] = LWIP_NETIF_NAME_0;
    netif->name[1] = LWIP_NETIF_NAME_1;

    /* output is the IP-to-link step, which for Ethernet is ARP; linkoutput
     * is what finally puts a built frame on the wire */
    netif->output = etharp_output;
    netif->linkoutput = netif_link_output;

    netif->mtu = LWIP_NETIF_MTU;

    /* This end needs an address of its own, distinct from the one in the
     * Ethernet Networking descriptor. That descriptor's iMACAddress is the
     * address the *host* gives its own interface (ECM 1.2 section 5.4), not
     * a shared address for the link, and a device that uses it too sends
     * every frame with the host's own address as the source.
     *
     * Unicast survives that - a reply addressed to the host is accepted
     * whatever the source says, which is why ARP, ICMP and TCP all work
     * with a shared address. Broadcast does not: a host that receives a
     * broadcast frame whose source is its own address treats it as its own
     * transmission looped back and drops it. Every DHCP OFFER this device
     * sent was discarded that way on Windows 10, with the server seeing 21
     * DISCOVERs and the client never answering an OFFER.
     *
     * Bit 2 of the first octet is flipped to derive it: that leaves bit 0
     * clear so the address stays unicast, and bit 1 set so it stays locally
     * administered, which is what makes it safe to invent. It is
     * deterministic, so it survives a reboot and the host's ARP cache stays
     * valid. Set PICO_USB_NCM_LWIP_OWN_MAC to 0 to go back to sharing the
     * host's address, which is only useful for reproducing the fault. */
    netif->hwaddr_len = ETH_HWADDR_LEN;
    memcpy(netif->hwaddr, usb_ncm_get_mac_address(state.ncm), ETH_HWADDR_LEN);

#if PICO_USB_NCM_LWIP_OWN_MAC
    /* Setting bit 1 first keeps that promise when an application gave the
     * function a universally administered address (config.mac_address), so
     * the derived one cannot fall in a vendor's range and collide with real
     * hardware. An address that was already local is unchanged by it. */
    netif->hwaddr[0] = (uint8_t) ((netif->hwaddr[0] | 0x02) ^ 0x04);
#endif

    /* ETHARP and ETHERNET are what make this an Ethernet interface rather
     * than a point-to-point one; BROADCAST lets ARP and DHCP work. The link
     * is deliberately not flagged up here: it comes up when the host
     * enables the data interface and not before. */
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;

    /* IGMP is off by default (see LWIP_IGMP), so this flag is usually
     * absent and costs nothing. An application that turns IGMP on needs it,
     * because without it lwIP never calls igmp_start() for this interface:
     * igmp_joingroup_netif() then fails, ip4_input() drops any multicast
     * whose group was never joined, and a responder that depends on one -
     * mDNS on 224.0.0.251, say - initialises cleanly and then hears
     * nothing. A failure with no error to print, which is the kind worth a
     * comment.
     *
     * Receiving multicast at all is the host's business rather than ours,
     * and it does forward it: a device with LWIP_IPV6 off counts a steady
     * trickle of discarded IPv6 neighbour discovery in
     * usb_ncm_lwip_frames_ipv6_discarded() on any shared or bridged link.
     * Sending it is governed by the host's packet filter instead - see
     * PICO_USB_NCM_HOST_PACKET_FILTER, which passes multicast on either of
     * the two filter bits and counts what it drops. */
#if LWIP_IGMP
    netif->flags |= NETIF_FLAG_IGMP;
#endif

    return ERR_OK;
}

/* lwip_init() is a once-per-boot call; see usb_ncm_lwip_init() */
static bool lwip_started;

static void add_netif(const usb_ncm_lwip_config_t *config) {
    ip4_addr_t address;
    ip4_addr_t netmask;
    ip4_addr_t gateway;

#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
    /* Nothing from the configuration: the lease decides. Added with
     * 0.0.0.0 throughout, which is what lwIP's DHCP client expects to start
     * from, and the address fields of the configuration are documented as
     * unused in this mode. */
    ip4_addr_set_zero(&address);
    ip4_addr_set_zero(&netmask);
    ip4_addr_set_zero(&gateway);
#else
    address_to_ip4(config->address, &address);

    if (address_is_unset(config->netmask)) {
        IP4_ADDR(&netmask, DEFAULT_NETMASK_OCTET, DEFAULT_NETMASK_OCTET, DEFAULT_NETMASK_OCTET, 0);
    } else {
        address_to_ip4(config->netmask, &netmask);
    }

    address_to_ip4(config->gateway, &gateway);
#endif

    /* ethernet_input, not ip4_input: the frames arriving here still have
     * their Ethernet headers on, and this device has no idea what protocol
     * is behind one until lwIP looks */
    if (netif_add(&state.netif, &address, &netmask, &gateway, NULL,
                  netif_driver_init, ethernet_input) == NULL) {
        return;
    }

    state.netif_added = true;

#if LWIP_NETIF_HOSTNAME
    netif_set_hostname(&state.netif, config->hostname);
#endif

    netif_set_default(&state.netif);

    /* Administratively up from the start; the *link* follows the host. The
     * two are separate in lwIP for exactly this case. */
    netif_set_up(&state.netif);
}

void usb_ncm_lwip_init(usb_ncm_t *ncm, const usb_ncm_lwip_config_t *config) {
    static const usb_ncm_callbacks_t callbacks = {
        /* frame_received stays NULL: the receive path is polled, because
         * calling lwIP from the USB interrupt is unsafe under NO_SYS=1.
         * This is the one thing in this file not to change. */
        .frame_received = NULL,
        .data_interface_enabled = on_data_interface_enabled,
    };

    /* A second call replaces the first rather than adding to it: take the
     * old interface out of lwIP's list before the state that describes it
     * is cleared, or the list is left pointing at a netif nothing owns. An
     * application does this once at start-up, but a test suite does it per
     * test and the device should survive a reconfiguration either way. */
    if (state.netif_added) {
        netif_remove(&state.netif);
    }

    memset(&state, 0, sizeof(state));

    state.ncm = ncm;

    if (config != NULL) {
        state.claim_frame = config->claim_frame;
        state.claim_context = config->claim_context;
        state.link_changed = config->link_changed;
#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
        state.dhcp_bound = config->dhcp_bound;
        state.dhcp_context = config->dhcp_context;
#endif
        state.link_context = config->link_context;
    }

    usb_ncm_set_callbacks(ncm, &callbacks);

    if (config == NULL || config->no_netif) {
        /* Dispatch only: no stack, nothing of lwIP initialised. A bridge to
         * an emulated network card wants exactly this, and must still get a
         * working path - claim every frame and inject with
         * usb_ncm_write_frame(). */
        return;
    }

    /* lwip_init() sets up the memory pools and the protocol state, and is
     * documented as a once-only call: doing it again would reset pools that
     * live pcbs are still in. The flag is what makes the reconfiguration
     * above safe. */
    if (!lwip_started) {
        lwip_init();
        lwip_started = true;
    }

    add_netif(config);
}

#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT

/* Polled rather than hooked on netif_set_status_callback(), which needs
 * LWIP_NETIF_STATUS_CALLBACK compiled in and fires for changes this layer
 * does not care about. The address is the thing an application is waiting
 * for, so the address is what is watched. */
/* Ask again from scratch when nothing has answered for a while.
 *
 * See PICO_USB_NCM_LWIP_DHCP_RESTART_MS for why: lwIP's backoff is right
 * for a network with no server and wrong for a host that is still getting
 * ready, and the second is the normal case on a USB link. Restarting
 * resets lwIP's tries to zero and sends a discover immediately.
 *
 * Only while the link is up and no address has been taken. A bound netif
 * is left entirely alone - renewal is lwIP's business and interfering with
 * it would turn a working lease into a fresh negotiation for no reason. */
static void restart_dhcp_if_unanswered(void) {
    uint32_t now_ms;

    if (PICO_USB_NCM_LWIP_DHCP_RESTART_MS == 0) {
        return;
    }

    if (!state.link_applied || !state.netif_added) {
        return;
    }

    if (!ip4_addr_isany_val(*netif_ip4_addr(&state.netif))) {
        return;             /* addressed; nothing to chase */
    }

    /* sys_now() rather than a second copy of the host-test conditional
     * above: it already returns milliseconds from whichever clock this
     * build has, and lwIP's own timers are measured against it, so a retry
     * interval judged by it cannot drift away from them. */
    now_ms = sys_now();

    /* A separate flag rather than a zero sentinel on the timestamp. Zero is
     * a perfectly good millisecond count, and treating it as "never
     * started" made this restart on every poll - which in the host tests
     * meant a fresh discover faster than the harness could drain them and
     * the run hung. Reached here with no valid timestamp - a link that was
     * already up when this code first ran - the clock starts now and the
     * first restart waits a full interval. */
    if (!state.dhcp_started_ms_valid) {
        state.dhcp_started_ms = now_ms;
        state.dhcp_started_ms_valid = true;
        return;
    }

    if ((now_ms - state.dhcp_started_ms) < PICO_USB_NCM_LWIP_DHCP_RESTART_MS) {
        return;
    }

    state.dhcp_started_ms = now_ms;

    /* The first call is the one apply_link_change() already made, so this
     * only counts the retries it adds */
    if (state.dhcp_restarts != UINT32_MAX) {
        state.dhcp_restarts++;
    }

    (void) dhcp_start(&state.netif);
}

static void report_lease_change(void) {
    uint32_t address;

    if (!state.netif_added) {
        return;
    }

    address = ip4_addr_get_u32(netif_ip4_addr(&state.netif));

    if (address == state.reported_address) {
        return;
    }

    state.reported_address = address;

    /* Only a lease arriving is reported, not one going away: an address of
     * 0.0.0.0 means the client is still working, and an application told
     * "no address" on the way to being told one would have to filter that
     * itself. The link callback already says when the link went. */
    if (address != 0 && state.dhcp_bound != NULL) {
        state.dhcp_bound(&state.netif, state.dhcp_context);
    }
}

#endif

/* lwIP is not reentrant, and a callback reached from inside the poll can
 * call it again - a blocking read on the network console, for one */
static bool poll_running;

static void poll_once(void) {
    if (state.link_pending) {
        apply_link_change();
    }

    receive_frames();

    /* lwIP's own clock: ARP expiry, TCP retransmission and the rest. It has
     * to be called from the same context as everything else, which is the
     * reason this whole layer is polled. */
    if (state.netif_added) {
        sys_check_timeouts();
    }

#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
    restart_dhcp_if_unanswered();
    report_lease_change();
#endif
}

void usb_ncm_lwip_poll(void) {
    if (state.ncm == NULL || poll_running) {
        return;
    }

    poll_running = true;
    poll_once();
    poll_running = false;
}

bool usb_ncm_lwip_in_poll(void) {
    return poll_running;
}

/* ------------------------------------------------------------------------- */
/* Accessors                                                                 */
/* ------------------------------------------------------------------------- */

struct netif *usb_ncm_lwip_netif(void) {
    return state.netif_added ? &state.netif : NULL;
}

usb_ncm_t *usb_ncm_lwip_interface(void) {
    return state.ncm;
}

bool usb_ncm_lwip_link_up(void) {
    return state.link_applied;
}

uint32_t usb_ncm_lwip_dhcp_restarts(void) {
#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
    return state.dhcp_restarts;
#else
    return 0;
#endif
}

uint32_t usb_ncm_lwip_frames_ipv6_discarded(void) {
    return state.frames_ipv6_discarded;
}

void usb_ncm_lwip_set_claim(usb_ncm_lwip_claim_t claim, void *context) {
    state.claim_frame = claim;
    state.claim_context = context;
}

uint32_t usb_ncm_lwip_frames_claimed(void) {
    return state.frames_claimed;
}

uint32_t usb_ncm_lwip_frames_to_stack(void) {
    return state.frames_to_stack;
}

uint32_t usb_ncm_lwip_frames_dropped(void) {
    return state.frames_dropped;
}

uint32_t usb_ncm_lwip_transmit_refused(void) {
    return state.transmit_refused;
}
