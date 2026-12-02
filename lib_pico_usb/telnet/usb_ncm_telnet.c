/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The network console's TCP side, on lwIP's raw API. See usb_ncm_telnet.h.
 *
 * Output from printf() can arrive on either core or in an interrupt, and
 * lwIP (NO_SYS=1) may only be called from the main loop. So output goes
 * into a ring under a lock, and usb_ncm_telnet_poll() moves it to TCP.
 * Input goes the other way: the recv callback, which runs inside
 * usb_ncm_lwip_poll(), fills a ring that any core may read.
 *
 * Unless the config asks for raw TCP, the device negotiates telnet options
 * on connecting (usb_ncm_telnet_options.h), answers the client's requests,
 * and doubles any 0xFF in its output, which telnet reserves for commands.
 * Negotiation bytes go straight to TCP, never through the output ring, so
 * they are not dropped, kept as history or sent after the data.
 *
 * Input is flow controlled rather than dropped. A pbuf that does not fit
 * the input ring is kept, and TCP is only told about the bytes taken, so
 * the window closes and the client holds the rest.
 */

#include "pico_usb/usb_ncm_telnet.h"
#include "usb_ncm_telnet_filter.h"
#include "usb_ncm_telnet_internal.h"
#include "usb_ncm_telnet_options.h"
#include "usb_ncm_telnet_ring.h"

#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "pico/platform.h"
#include "pico/sync.h"

#if (PICO_USB_NCM_TELNET_TX_BUFFER_SIZE & (PICO_USB_NCM_TELNET_TX_BUFFER_SIZE - 1)) != 0
#error "PICO_USB_NCM_TELNET_TX_BUFFER_SIZE must be a power of two"
#endif
#if (PICO_USB_NCM_TELNET_RX_BUFFER_SIZE & (PICO_USB_NCM_TELNET_RX_BUFFER_SIZE - 1)) != 0
#error "PICO_USB_NCM_TELNET_RX_BUFFER_SIZE must be a power of two"
#endif

/* Output is copied out of the ring in pieces of this size, so that the lock
 * is not held across tcp_write() */
#define TELNET_STAGING_SIZE     512

/* Negotiation waiting to be sent: the opening offer, or a few replies */
#define TELNET_REPLIES_SIZE     24

static struct {
    bool initialised;
    bool no_replay;
    bool raw;
    uint8_t lwip_core;

    critical_section_t lock;
    telnet_ring_t tx;
    telnet_ring_t rx;

    struct tcp_pcb *listener;
    struct tcp_pcb *client;
    volatile bool connected;

    struct pbuf *pending;           /* input not yet taken into the ring */
    uint16_t pending_offset;
    telnet_filter_t filter;
    telnet_options_t options;

    uint8_t replies[TELNET_REPLIES_SIZE];
    uint8_t replies_length;

    usb_ncm_telnet_stats_t stats;
} telnet;

static uint8_t tx_storage[PICO_USB_NCM_TELNET_TX_BUFFER_SIZE];
static uint8_t rx_storage[PICO_USB_NCM_TELNET_RX_BUFFER_SIZE];
static uint8_t staging[TELNET_STAGING_SIZE];

/* ------------------------------------------------------------------------- */
/* Input                                                                     */
/* ------------------------------------------------------------------------- */

static void free_pending(void) {
    if (telnet.pending != NULL) {
        pbuf_free(telnet.pending);
        telnet.pending = NULL;
    }
    telnet.pending_offset = 0;
}

/* Room for one more reply. Input stops while there is none, so that no
 * reply is lost; it resumes once the replies have gone. */
static bool reply_room(void) {
    return telnet.replies_length + TELNET_REPLY_LENGTH <= TELNET_REPLIES_SIZE;
}

static void answer_option(void) {
    if (telnet.raw) {
        return;
    }

    telnet.replies_length += (uint8_t) telnet_options_answer(&telnet.options, telnet.filter.verb,
                                                             telnet.filter.option,
                                                             &telnet.replies[telnet.replies_length]);
}

/* Main loop. Straight to TCP, ahead of any output. */
static void send_replies(void) {
    if (telnet.replies_length == 0 || telnet.client == NULL) {
        return;
    }

    if (tcp_write(telnet.client, telnet.replies, telnet.replies_length, TCP_WRITE_FLAG_COPY) != ERR_OK) {
        telnet.stats.write_errors++;   /* tried again on the next poll */
        return;
    }

    telnet.replies_length = 0;
    tcp_output(telnet.client);
}

/* Filter pending bytes into the input ring while it has room. Returns how
 * many raw bytes were taken. Under the lock: readers are on any core. */
static uint16_t filter_into_ring(void) {
    uint16_t start = telnet.pending_offset;
    uint16_t offset = start;

    critical_section_enter_blocking(&telnet.lock);

    while (offset < telnet.pending->tot_len && telnet_ring_space(&telnet.rx) > 0
           && reply_room()) {
        int byte = telnet_filter_byte(&telnet.filter, pbuf_get_at(telnet.pending, offset));

        if (byte >= 0) {
            uint8_t kept = (uint8_t) byte;

            telnet_ring_write(&telnet.rx, &kept, 1);
            telnet.stats.bytes_received++;
        } else if (byte == TELNET_FILTER_OPTION) {
            answer_option();
        }
        offset++;
    }

    critical_section_exit(&telnet.lock);

    telnet.pending_offset = offset;
    return (uint16_t) (offset - start);
}

/* Stops when the input ring is full, or when replies are waiting that
 * TCP will not take yet */
static void take_pending_input(void) {
    while (telnet.pending != NULL) {
        uint16_t taken = filter_into_ring();

        if (taken > 0 && telnet.client != NULL) {
            tcp_recved(telnet.client, taken);
        }

        if (telnet.pending_offset == telnet.pending->tot_len) {
            free_pending();
        }

        send_replies();

        if (taken == 0) {
            break;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* The client                                                                */
/* ------------------------------------------------------------------------- */

static void forget_client(void) {
    telnet.client = NULL;
    telnet.connected = false;
    free_pending();
}

static void detach_callbacks(struct tcp_pcb *pcb) {
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_err(pcb, NULL);
}

/* Returns true if the pcb had to be aborted, which a recv callback must
 * report to lwIP as ERR_ABRT */
static bool close_client(void) {
    struct tcp_pcb *pcb = telnet.client;
    bool aborted = false;

    if (pcb == NULL) {
        return false;
    }

    detach_callbacks(pcb);
    forget_client();

    if (tcp_close(pcb) != ERR_OK) {
        tcp_abort(pcb);
        aborted = true;
    }

    return aborted;
}

static void abort_client(void) {
    struct tcp_pcb *pcb = telnet.client;

    if (pcb == NULL) {
        return;
    }

    detach_callbacks(pcb);
    forget_client();
    tcp_abort(pcb);
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void) arg;
    (void) pcb;

    if (p == NULL) {
        return close_client() ? ERR_ABRT : ERR_OK;     /* the client closed */
    }

    if (err != ERR_OK) {
        pbuf_free(p);
        return err;
    }

    if (telnet.pending == NULL) {
        telnet.pending = p;
        telnet.pending_offset = 0;
    } else {
        pbuf_cat(telnet.pending, p);
    }

    take_pending_input();
    return ERR_OK;
}

/* The pcb has already been freed by lwIP */
static void on_error(void *arg, err_t err) {
    (void) arg;
    (void) err;
    forget_client();
}

/* Queued here and sent from the poll, before any output */
static void offer_options(void) {
    telnet.replies_length = 0;

    if (!telnet.raw) {
        telnet.replies_length = (uint8_t) telnet_options_offer(&telnet.options, telnet.replies);
    }
}

static void reset_for_new_client(void) {
    telnet.filter = (telnet_filter_t) { 0 };
    offer_options();

    critical_section_enter_blocking(&telnet.lock);
    telnet_ring_clear(&telnet.rx);
    if (telnet.no_replay) {
        telnet_ring_clear(&telnet.tx);
    }
    critical_section_exit(&telnet.lock);
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void) arg;

    if (err != ERR_OK || pcb == NULL) {
        return ERR_VAL;
    }

    if (telnet.client != NULL) {
        abort_client();
        telnet.stats.replaced++;
    }

    reset_for_new_client();

    telnet.client = pcb;
    telnet.connected = true;
    telnet.stats.connections++;

    tcp_nagle_disable(pcb);         /* a keystroke's echo should not wait */
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, on_recv);
    tcp_err(pcb, on_error);

    return ERR_OK;
}

/* ------------------------------------------------------------------------- */
/* Output                                                                    */
/* ------------------------------------------------------------------------- */

static uint32_t peek_output(uint32_t limit) {
    uint32_t count;

    critical_section_enter_blocking(&telnet.lock);
    count = telnet_ring_peek(&telnet.tx, staging, limit);
    critical_section_exit(&telnet.lock);

    return count;
}

/* While connected only this function removes from the output ring, so the
 * bytes peeked are still the front of it when they are discarded */
static void discard_output(uint32_t count) {
    critical_section_enter_blocking(&telnet.lock);
    telnet_ring_discard(&telnet.tx, count);
    critical_section_exit(&telnet.lock);
}

static uint32_t min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

/* How much of the staged output to send as it is: all of it on raw TCP,
 * otherwise up to the first 0xFF, which telnet sends doubled */
static uint32_t plain_length(uint32_t count) {
    if (telnet.raw) {
        return count;
    }

    for (uint32_t i = 0; i < count; i++) {
        if (staging[i] == TELNET_IAC) {
            return i;
        }
    }

    return count;
}

/* Sends what it can of the staged output and returns how many of those
 * bytes were taken, 0 if TCP took none */
static uint32_t write_staged(uint32_t count) {
    static const uint8_t escaped_iac[2] = { TELNET_IAC, TELNET_IAC };
    uint32_t plain = plain_length(count);
    err_t err;

    if (plain > 0) {
        err = tcp_write(telnet.client, staging, (u16_t) plain, TCP_WRITE_FLAG_COPY);
        return err == ERR_OK ? plain : 0;
    }

    if (tcp_sndbuf(telnet.client) < sizeof(escaped_iac)) {
        return 0;
    }

    err = tcp_write(telnet.client, escaped_iac, sizeof(escaped_iac), TCP_WRITE_FLAG_COPY);
    return err == ERR_OK ? 1 : 0;
}

static void send_output(void) {
    bool wrote = false;

    while (telnet.client != NULL && telnet.replies_length == 0) {
        uint32_t room = min_u32(tcp_sndbuf(telnet.client), TELNET_STAGING_SIZE);
        uint32_t count = room > 0 ? peek_output(room) : 0;
        uint32_t sent;

        if (count == 0) {
            break;
        }

        sent = write_staged(count);
        if (sent == 0) {
            telnet.stats.write_errors++;   /* ERR_MEM: the next poll tries again */
            break;
        }

        discard_output(sent);
        telnet.stats.bytes_sent += sent;
        wrote = true;
    }

    if (wrote) {
        tcp_output(telnet.client);
    }
}

/* ------------------------------------------------------------------------- */
/* Public                                                                    */
/* ------------------------------------------------------------------------- */

static bool open_listener(uint16_t port) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);

    if (pcb == NULL) {
        return false;
    }

    if (tcp_bind(pcb, IP_ANY_TYPE, port) != ERR_OK) {
        tcp_close(pcb);
        return false;
    }

    telnet.listener = tcp_listen(pcb);
    if (telnet.listener == NULL) {
        tcp_close(pcb);            /* not freed by a failed tcp_listen() */
        return false;
    }

    tcp_accept(telnet.listener, on_accept);
    return true;
}

bool usb_ncm_telnet_init(const usb_ncm_telnet_config_t *config) {
    uint16_t port = PICO_USB_NCM_TELNET_PORT;

    if (telnet.initialised) {
        return false;
    }

    if (config != NULL) {
        telnet.no_replay = config->no_replay;
        telnet.raw = config->raw;
        if (config->port != 0) {
            port = config->port;
        }
    }

    critical_section_init(&telnet.lock);
    telnet_ring_init(&telnet.tx, tx_storage, sizeof(tx_storage));
    telnet_ring_init(&telnet.rx, rx_storage, sizeof(rx_storage));
    telnet.lwip_core = (uint8_t) get_core_num();
    telnet.initialised = true;

    return open_listener(port);
}

void usb_ncm_telnet_poll(void) {
    if (!telnet.initialised) {
        return;
    }

    send_replies();
    take_pending_input();
    send_output();
}

bool usb_ncm_telnet_connected(void) {
    return telnet.connected;
}

uint32_t usb_ncm_telnet_write(const uint8_t *data, uint32_t len) {
    uint32_t taken = len;

    if (!telnet.initialised || len == 0) {
        return 0;
    }

    critical_section_enter_blocking(&telnet.lock);

    if (telnet.connected) {
        taken = telnet_ring_write(&telnet.tx, data, len);
        telnet.stats.tx_dropped += len - taken;
    } else {
        telnet.stats.tx_overwritten += telnet_ring_write_overwrite(&telnet.tx, data, len);
    }

    critical_section_exit(&telnet.lock);

    return taken;
}

uint32_t usb_ncm_telnet_read(uint8_t *data, uint32_t len) {
    uint32_t count;

    if (!telnet.initialised) {
        return 0;
    }

    critical_section_enter_blocking(&telnet.lock);
    count = telnet_ring_read(&telnet.rx, data, len);
    critical_section_exit(&telnet.lock);

    return count;
}

int usb_ncm_telnet_read_char(void) {
    uint8_t c;

    return usb_ncm_telnet_read(&c, 1) == 1 ? c : -1;
}

const usb_ncm_telnet_stats_t *usb_ncm_telnet_get_stats(void) {
    return &telnet.stats;
}

bool usb_ncm_telnet_on_lwip_context(void) {
    return telnet.initialised
        && get_core_num() == telnet.lwip_core
        && __get_current_exception() == 0;
}
