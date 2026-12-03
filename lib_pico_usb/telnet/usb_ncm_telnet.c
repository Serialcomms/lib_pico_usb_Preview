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

#include "pico_usb/usb_ncm_lwip.h"

#include "lwip/pbuf.h"
#include "lwip/sys.h"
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

/* A dead client is noticed after idle + interval * count: about 18 s */
#define TELNET_KEEPALIVE_IDLE_MS        10000
#define TELNET_KEEPALIVE_INTERVAL_MS    2000
#define TELNET_KEEPALIVE_COUNT          4

/* After the client half-closes: close once there has been nothing to send
 * or read for this long, which gives the application time to answer the
 * last input; and in any case after the longer limit */
#define TELNET_HALF_CLOSE_LINGER_MS     500
#define TELNET_HALF_CLOSE_LIMIT_MS      30000

static struct {
    bool initialised;
    bool lock_ready;                /* critical_section_init() done: once only */
    bool half_closed;               /* the client sent FIN: finish output, then close */
    uint32_t half_closed_ms;        /* sys_now() when the FIN arrived */
    uint32_t half_close_quiet_ms;   /* sys_now() when there was last something to do */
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

/* Input is copied out of the pbuf chain in chunks of this size, outside
 * the lock, and filtered into the ring under it */
#define TELNET_INPUT_CHUNK      64

/* Filter pending bytes into the input ring while it has room. Returns how
 * many raw bytes were taken. The ring is written under the lock, as readers
 * are on any core; the copy out of the pbuf chain - a walk from its start
 * for each access - is done before taking it, a chunk at a time, so
 * interrupts are not held off for long. */
static uint16_t filter_into_ring(void) {
    uint16_t start = telnet.pending_offset;
    uint16_t offset = start;

    while (offset < telnet.pending->tot_len) {
        uint8_t chunk[TELNET_INPUT_CHUNK];
        uint16_t wanted = (uint16_t) (telnet.pending->tot_len - offset);
        uint16_t got;
        uint16_t used = 0;

        if (wanted > sizeof(chunk)) {
            wanted = sizeof(chunk);
        }

        got = pbuf_copy_partial(telnet.pending, chunk, wanted, offset);
        if (got == 0) {
            break;
        }

        critical_section_enter_blocking(&telnet.lock);

        while (used < got && telnet_ring_space(&telnet.rx) > 0 && reply_room()) {
            /* Raw TCP carries arbitrary bytes: 0xFF, CR NUL and the rest
             * reach the application as sent, matching the output side,
             * which raw mode also leaves alone */
            int byte = telnet.raw ? chunk[used] : telnet_filter_byte(&telnet.filter, chunk[used]);

            if (byte >= 0) {
                uint8_t kept = (uint8_t) byte;

                telnet_ring_write(&telnet.rx, &kept, 1);
                telnet.stats.bytes_received++;
            } else if (byte == TELNET_FILTER_OPTION) {
                answer_option();
            }
            used++;
        }

        critical_section_exit(&telnet.lock);

        offset = (uint16_t) (offset + used);
        if (used < got) {
            break;                  /* ring full, or replies waiting */
        }
    }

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
    telnet.half_closed = false;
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

    /* The client has finished sending (FIN), which is not the same as
     * having gone: `nc -N` and scripted clients send a command and then
     * half-close, and still want the reply. Input already received is
     * still delivered and output still sent; finish_half_close() closes
     * once both have drained. */
    if (p == NULL) {
        if (!telnet.half_closed) {
            telnet.half_closed = true;
            telnet.half_closed_ms = sys_now();
            telnet.half_close_quiet_ms = telnet.half_closed_ms;
        }
        return ERR_OK;
    }

    /* Anything but ERR_OK or ERR_ABRT makes lwIP keep p to offer again,
     * so having freed it, ERR_OK must be returned */
    if (err != ERR_OK) {
        pbuf_free(p);
        return ERR_OK;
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

    /* A host that vanishes - unplugged, slept - would otherwise leave this
     * client "connected" for good, with output counted as dropped rather
     * than kept as history for the next one */
    ip_set_option(pcb, SOF_KEEPALIVE);
    pcb->keep_idle = TELNET_KEEPALIVE_IDLE_MS;
#if LWIP_TCP_KEEPALIVE
    pcb->keep_intvl = TELNET_KEEPALIVE_INTERVAL_MS;
    pcb->keep_cnt = TELNET_KEEPALIVE_COUNT;
#endif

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
 * otherwise up to the first 0xFF, which telnet sends doubled, or the first
 * CR, which it sends as CR LF or CR NUL (RFC 854) */
static uint32_t plain_length(uint32_t count) {
    if (telnet.raw) {
        return count;
    }

    for (uint32_t i = 0; i < count; i++) {
        if (staging[i] == TELNET_IAC || staging[i] == '\r') {
            return i;
        }
    }

    return count;
}

/* Two bytes that stand for the first `consumed` staged ones. Returns
 * consumed, or 0 if TCP took nothing. */
static uint32_t write_pair(const uint8_t pair[2], uint32_t consumed) {
    if (tcp_sndbuf(telnet.client) < 2) {
        return 0;
    }

    return tcp_write(telnet.client, pair, 2, TCP_WRITE_FLAG_COPY) == ERR_OK ? consumed : 0;
}

/* Sends what it can of the staged output and returns how many of those
 * bytes were taken, 0 if TCP took none */
static uint32_t write_staged(uint32_t count) {
    static const uint8_t escaped_iac[2] = { TELNET_IAC, TELNET_IAC };
    static const uint8_t cr_lf[2] = { '\r', '\n' };
    static const uint8_t cr_nul[2] = { '\r', '\0' };
    uint32_t plain = plain_length(count);
    err_t err;

    if (plain > 0) {
        err = tcp_write(telnet.client, staging, (u16_t) plain, TCP_WRITE_FLAG_COPY);
        return err == ERR_OK ? plain : 0;
    }

    if (staging[0] == TELNET_IAC) {
        return write_pair(escaped_iac, 1);
    }

    /* A CR: as CR LF when a LF follows, otherwise as CR NUL, which a
     * telnet client reads as a bare carriage return. A CR that ends what
     * was staged goes as CR NUL too; should a LF turn out to follow, the
     * client shows CR NUL LF just as it would CR LF. */
    if (count >= 2 && staging[1] == '\n') {
        return write_pair(cr_lf, 2);
    }

    return write_pair(cr_nul, 1);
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

    /* Once only: each critical_section_init() claims a hardware spin lock,
     * and a failed init below may be retried */
    if (!telnet.lock_ready) {
        critical_section_init(&telnet.lock);
        telnet.lock_ready = true;
    }

    telnet_ring_init(&telnet.tx, tx_storage, sizeof(tx_storage));
    telnet_ring_init(&telnet.rx, rx_storage, sizeof(rx_storage));
    telnet.lwip_core = (uint8_t) get_core_num();

    /* Initialised only once listening: a failure (port in use, no memory)
     * can then be retried rather than refused for good */
    telnet.initialised = open_listener(port);

    return telnet.initialised;
}

/* After the client's FIN (see on_recv): close once input and output have
 * both drained and stayed so for TELNET_HALF_CLOSE_LINGER_MS, or after
 * TELNET_HALF_CLOSE_LIMIT_MS whatever is left */
static void finish_half_close(void) {
    struct tcp_pcb *pcb = telnet.client;
    uint32_t now;
    bool drained;

    if (pcb == NULL || !telnet.half_closed) {
        return;
    }

    now = sys_now();

    critical_section_enter_blocking(&telnet.lock);
    drained = telnet_ring_count(&telnet.tx) == 0 && telnet_ring_count(&telnet.rx) == 0;
    critical_section_exit(&telnet.lock);

    drained = drained && telnet.pending == NULL && telnet.replies_length == 0
              && pcb->unsent == NULL && pcb->unacked == NULL;

    if (!drained) {
        telnet.half_close_quiet_ms = now;
    }

    if (now - telnet.half_close_quiet_ms < TELNET_HALF_CLOSE_LINGER_MS
        && now - telnet.half_closed_ms < TELNET_HALF_CLOSE_LIMIT_MS) {
        return;
    }

    /* Input the application never took is acknowledged before closing:
     * lwIP resets rather than closes a connection with data unread */
    if (telnet.pending != NULL) {
        tcp_recved(pcb, (u16_t) (telnet.pending->tot_len - telnet.pending_offset));
    }

    (void) close_client();
}

void usb_ncm_telnet_poll(void) {
    /* Not re-entered from a callback it causes - lwIP's output path, or a
     * stdio read inside one - which would interleave two send_output()s on
     * the one staging buffer between its peek and its discard */
    static bool running;

    if (!telnet.initialised || running) {
        return;
    }

    running = true;

    /* With the USB link down there is no path to the client, as the HTTP
     * example also assumes: let it go now, so that output is kept as
     * history for whoever connects next rather than dropped */
    if (telnet.client != NULL && !usb_ncm_lwip_link_up()) {
        abort_client();
    }

    send_replies();
    take_pending_input();
    send_output();
    finish_half_close();
    running = false;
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
