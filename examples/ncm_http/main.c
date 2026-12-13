/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ncm_http: ncm_ntp plus a web server. Takes a DHCP lease from the host, sets
 * the always-on timer from NTP, and serves one self-refreshing page of what
 * the board knows about itself: http://rp2350.local/ (or rp2040.local), or
 * the address on the console.
 *
 * HOST. Set up sharing or bridging first (docs/HOST_SETUP.md). Under ICS or
 * NAT only the host can reach the page; docs/HOST_SERVER_ACCESS.md covers
 * reaching it from elsewhere.
 *
 * RAW TCP API, not pico_lwip_http: every byte of the page is a reading taken
 * at request time, so httpd's generated static filesystem buys nothing. The
 * HTTP logic is in http_server.c, free of lwIP, so the host tests can drive
 * it. Split requests, responses larger than one tcp_write(), ERR_MEM,
 * vanishing clients and concurrent connections are each handled where they
 * occur.
 *
 * MAIN LOOP. lwIP runs with NO_SYS=1; every tcp_* callback is reached from
 * usb_ncm_lwip_poll() in the main loop, never the USB interrupt. Only the
 * interrupt can move to core 1 (USB_IRQ_CORE=1). The one state read from two
 * contexts is the always-on timer; see clock_read().
 *
 * CONSOLE. A USB serial port by default, telnet / raw TCP on port 23
 * (HTTP_CONSOLE=telnet or tcp), or SSH on port 22 (HTTP_CONSOLE=ssh, with
 * SSH_USER and SSH_PASSWORD). With any but the default the device has no
 * serial port.
 *
 * BUILD OPTIONS
 *
 *   -DNTP_SERVER=time.cloudflare.com        fallback NTP server name
 *   -DHTTP_PORT=8080                        listening port
 *   -DHTTP_REFRESH_SECONDS=5                page auto-refresh, 0 = off
 *   -DHTTP_MAX_CONNECTIONS=3                connection slots
 *   -DHTTP_BODY_MAX=3584                    page buffer per slot
 *   -DHTTP_WRITE_CHUNK_MAX=1460             see pump_response()
 *   -DHTTP_TEMPERATURE=0                    leave out the chip sensor
 *   -DHTTP_MDNS_NAME=rp2350                 mDNS name; empty for none
 *   -DHTTP_CONSOLE=usb|telnet|tcp|ssh       console
 *   -DSSH_USER=pico -DSSH_PASSWORD=...      ssh login
 *   -DUSB_CONNECT_DELAY_MS=0                delay before connecting
 *   -DDEVICE_VERSION=0x0101                 new identity for Windows' cache
 *   -DUSB_IRQ_CORE=1                        USB interrupt on core 1
 *
 * DEVICE_VERSION: Windows caches the Microsoft OS descriptor answer per
 * vendor ID, product ID and device version. A cached failure leaves the
 * adapter at Code 28; a new version is a new device
 * (docs/HOST_WINDOWS.md, "Recovering the machine").
 */

#include <stdio.h>
#include <stdlib.h>         /* setenv(), for the time zone note below */
#include <string.h>
#include <time.h>

#include "pico/stdlib.h"

/* 1: the console is a TCP connection to the device (HTTP_CONSOLE=telnet in
 * CMake), and the device is a plain network adapter with no serial port */
#ifndef HTTP_CONSOLE_TELNET
#define HTTP_CONSOLE_TELNET     0
#endif

/* 1: that connection is raw TCP, for nc, with no telnet negotiation
 * (HTTP_CONSOLE=tcp) */
#ifndef HTTP_CONSOLE_RAW
#define HTTP_CONSOLE_RAW        0
#endif

/* 1: the console is an SSH session (HTTP_CONSOLE=ssh in CMake) */
#ifndef HTTP_CONSOLE_SSH
#define HTTP_CONSOLE_SSH        0
#endif
#include "pico/unique_id.h"
#include "pico/version.h"
#include "pico/aon_timer.h"
#include "pico/mutex.h"
#include "hardware/watchdog.h"
#include "pico/util/datetime.h"

#if HAS_POWMAN_TIMER
#include "hardware/powman.h"
#endif

#if HTTP_TEMPERATURE
#include "hardware/adc.h"
#endif

#include "pico_usb/usb_device.h"
#include "pico_usb/usb_ncm.h"
#include "pico_usb/usb_ncm_lwip.h"
#if HTTP_CONSOLE_TELNET
#include "pico_usb/usb_ncm_telnet.h"
#elif HTTP_CONSOLE_SSH
#include "pico_usb/usb_ncm_sshd.h"
#else
#include "pico_usb/usb_cdc.h"
#endif
#include "pico_usb/usb_ms_os.h"

#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/ip4_addr.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/stats.h"
#include "lwip/tcp.h"
#include "lwip/apps/sntp.h"

#if HTTP_MDNS
#include "lwip/apps/mdns.h"
#endif

#include "http_server.h"

#include "build_version.h"  /* BUILD_GIT_HASH, generated at build time */

#if USB_IRQ_CORE == 1
#include "pico_usb/usb_multicore.h"
#endif

#if PICO_RP2350
#define CHIP_NAME       "RP2350"
#define AON_TIMER_NAME  "POWMAN"
#else
#define CHIP_NAME       "RP2040"
#define AON_TIMER_NAME  "RTC"
#endif

/* How often the status is examined, and how often it is printed when
 * nothing about it has changed. Two different things: the line is composed
 * every STATUS_INTERVAL_MS and printed only when it differs from the last
 * one, with a heartbeat every STATUS_HEARTBEAT_MS so that a board sitting
 * happily still says so. */
#define STATUS_INTERVAL_MS      5000
#define STATUS_HEARTBEAT_MS     60000
#define MENU_TIMEOUT_MS         10000

#ifndef HTTP_PORT
#define HTTP_PORT               80
#endif

/* The page refreshes itself, because a clock that does not tick is a
 * strange thing to look at and because the counters are the reason anyone
 * is looking. Five seconds matches the console's status interval.
 *
 * A meta refresh rather than JavaScript: there is no route to a CDN from
 * this device's point of view - with ICS the host can reach the board and
 * the board can reach the internet, but the page is loaded from the board
 * and anything it referenced would have to come from the board too - and a
 * page that depends on a script it cannot fetch looks broken in a way that
 * invites debugging the network. Zero turns it off. */
#ifndef HTTP_REFRESH_SECONDS
#define HTTP_REFRESH_SECONDS    5
#endif

/* A connection that has been open this long with nothing happening on it
 * is closed. See http_conn_is_idle(): three sockets opened by something
 * that then says nothing would otherwise take the server out of service
 * with no counter moving and nothing in the log. */
#ifndef HTTP_IDLE_TIMEOUT_MS
#define HTTP_IDLE_TIMEOUT_MS    10000
#endif

/* The most this program hands tcp_write() in one call - see
 * pump_response(). TCP_MSS by default, which is as much as a segment can
 * carry anyway; smaller on purpose is a test tool. */
#ifndef HTTP_WRITE_CHUNK_MAX
#define HTTP_WRITE_CHUNK_MAX    TCP_MSS
#endif

#ifndef HTTP_TEMPERATURE
#define HTTP_TEMPERATURE        1
#endif

/* This example's CMakeLists.txt always passes DEVICE_VERSION in, with the
 * same default, so changing the value below alone has no effect on a CMake
 * build - set it there or on the command line instead. The fallback is here
 * only for building this file outside that CMakeLists. Getting this wrong
 * is not hypothetical: bumping the value here and not the one in CMake
 * produced a build that still reported 0x0100, which only the host's
 * registry revealed. */
#ifndef DEVICE_VERSION
#define DEVICE_VERSION          0x0100
#endif

/* The suffix on the .uf2 this was built as, passed in by CMake. Printed in
 * the banner and on the page so that both say which file is actually on
 * the board, which the git hash alone does not: several .uf2 files can
 * share a commit and only their names tell them apart. */
#ifndef BUILD_UF2_VERSION
#define BUILD_UF2_VERSION       "(no version set)"
#endif

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

static usb_ncm_t net;

/* ------------------------------------------------------------------------- */
/* Console: a USB serial port, or a TCP connection                           */
/* ------------------------------------------------------------------------- */

#if HTTP_CONSOLE_TELNET

static bool console_listener_open;
static uint32_t console_sessions_seen;

/* Nothing to register on USB: the console rides on the network interface */
static void console_register(void) {
}

/* After usb_ncm_lwip_init(), which starts the stack the listener needs */
static void console_start(void) {
    static const usb_ncm_telnet_config_t telnet_config = {
        .raw = HTTP_CONSOLE_RAW,
    };

    console_listener_open = usb_ncm_telnet_init(&telnet_config);
    usb_ncm_telnet_stdio_init();
}

static void console_poll(void) {
    usb_ncm_telnet_poll();
}

static bool console_ready(void) {
    return usb_ncm_telnet_connected();
}

static int console_read_char(void) {
    return usb_ncm_telnet_read_char();
}

/* True once for each client that connects, so every session opens with
 * the banner rather than only the first */
static bool console_new_session(void) {
    uint32_t sessions = usb_ncm_telnet_get_stats()->connections;

    if (sessions == console_sessions_seen) {
        return false;
    }

    console_sessions_seen = sessions;
    return true;
}

static void console_describe(void) {
    printf("console       %s on port %u%s\n", HTTP_CONSOLE_RAW ? "raw TCP" : "telnet",
           (unsigned) PICO_USB_NCM_TELNET_PORT,
           console_listener_open ? "" : " - listener did NOT open");
}

static void console_print_counters(void) {
    const usb_ncm_telnet_stats_t *stats = usb_ncm_telnet_get_stats();

    printf("telnet sessions       %lu (%lu replaced by a newer one)\n",
           (unsigned long) stats->connections, (unsigned long) stats->replaced);
    printf("telnet bytes          %lu out, %lu in\n",
           (unsigned long) stats->bytes_sent, (unsigned long) stats->bytes_received);
    printf("telnet output lost    %lu while connected %s, %lu from history\n",
           (unsigned long) stats->tx_dropped,
           stats->tx_dropped == 0 ? "ok" : "raise PICO_USB_NCM_TELNET_TX_BUFFER_SIZE",
           (unsigned long) stats->tx_overwritten);
    printf("telnet write retries  %lu\n", (unsigned long) stats->write_errors);
}

#elif HTTP_CONSOLE_SSH

static bool console_listener_open;
static uint32_t console_sessions_seen;

/* Nothing to register on USB: the console rides on the network interface */
static void console_register(void) {
}

/* After usb_ncm_lwip_init(), and before usb_device_init(): the first start
 * creates the host key and writes it to flash */
static void console_start(void) {
    static const uint8_t password_sha256[32] = { HTTP_SSH_PASSWORD_SHA256 };
    static const usb_ncm_sshd_config_t sshd_config = {
        .user = HTTP_SSH_USER,
        .password_sha256 = password_sha256,
    };

    console_listener_open = usb_ncm_sshd_init(&sshd_config);
    usb_ncm_sshd_stdio_init();
}

static void console_poll(void) {
    usb_ncm_sshd_poll();
}

static bool console_ready(void) {
    return usb_ncm_sshd_connected();
}

static int console_read_char(void) {
    return usb_ncm_sshd_read_char();
}

/* True once for each login, so every session opens with the banner */
static bool console_new_session(void) {
    uint32_t sessions = usb_ncm_sshd_get_stats()->sessions;

    if (sessions == console_sessions_seen) {
        return false;
    }

    console_sessions_seen = sessions;
    return true;
}

static void console_describe(void) {
    char fingerprint[USB_NCM_SSHD_FINGERPRINT_SIZE];

    usb_ncm_sshd_host_key_fingerprint(fingerprint);
    printf("console       ssh %s@ on port %u%s\n", HTTP_SSH_USER, (unsigned) PICO_USB_NCM_SSHD_PORT,
           console_listener_open ? "" : " - host key or listener FAILED");
    printf("host key      ECDSA %s\n", fingerprint);
}

static void console_print_counters(void) {
    const usb_ncm_sshd_stats_t *stats = usb_ncm_sshd_get_stats();

    printf("ssh connections       %lu (%lu refused while busy)\n",
           (unsigned long) stats->connections, (unsigned long) stats->refused);
    printf("ssh logins            %lu, %lu wrong passwords, %lu protocol errors\n",
           (unsigned long) stats->sessions, (unsigned long) stats->auth_failures,
           (unsigned long) stats->protocol_errors);
    printf("ssh key exchange      %lu ms\n", (unsigned long) stats->handshake_ms);
    printf("ssh bytes             %lu out, %lu in\n",
           (unsigned long) stats->bytes_sent, (unsigned long) stats->bytes_received);
    printf("ssh output lost       %lu while connected, %lu from history\n",
           (unsigned long) stats->tx_dropped, (unsigned long) stats->tx_overwritten);
}

#else

static usb_cdc_t console;

static void console_register(void) {
    static const usb_cdc_config_t cdc_config = {
        .name = "ncm_http console",
    };

    usb_cdc_init(&console, &cdc_config);
    usb_cdc_stdio_init(&console);
}

static void console_start(void) {
}

static void console_poll(void) {
}

static bool console_ready(void) {
    return usb_cdc_connected(&console);
}

static int console_read_char(void) {
    return usb_cdc_read_char(&console);
}

static bool console_new_session(void) {
    return false;
}

static void console_describe(void) {
    printf("console       USB serial port\n");
}

static void console_print_counters(void) {
}

#endif


/* What the device has achieved so far, which is what the LED shows and what
 * the status line says. It only ever moves forwards, except back to
 * STAGE_NO_LINK when the host takes the interface down. */
typedef enum {
    STAGE_NO_LINK = 0,      /* the host has not enabled the interface */
    STAGE_WAITING_LEASE,    /* asking for an address, or checking the one offered */
    STAGE_SERVING,          /* addressed, and the listener is open */
} stage_t;

static stage_t stage;
static volatile bool banner_pending;
static bool link_up;
static bool link_reported = true;
static bool lease_reported = true;
static bool sntp_running;
static bool first_request_reported;

/* Set when a reply has been accepted and the console has not said so yet.
 * The clock is set from lwIP's SNTP callback, and the reporting is left to
 * the main loop like every other event here, so that nothing prints from a
 * context where the console may not be readable. */
static volatile bool ntp_update_pending;
static int64_t ntp_adjustment_ms;       /* how far the clock moved */
static bool ntp_first_update;
static time_t ntp_last_update_at;       /* wall clock of it, 0 = none yet */

static struct {
    uint32_t frames;
    uint32_t time_updates;
    uint32_t time_skipped;
    uint32_t last_frame_ms;         /* 0 = nothing received yet */
    uint32_t last_update_ms;        /* 0 = the clock has not been set here */
    uint32_t link_up_ms;            /* when the host last brought it up */
    uint32_t dhcp_tries_earlier;    /* attempts before the current message */
    uint8_t dhcp_tries_now;         /* lwIP's count for the message in flight */
    uint32_t longest_gap_ms;        /* longest silence that ended in a frame */
} counters;

/* ------------------------------------------------------------------------- */
/* LED                                                                       */
/* ------------------------------------------------------------------------- */

/* The LED reports the stage rather than traffic, because the interesting
 * question on this example is how far it has got and the answer takes the
 * best part of a minute. On a board with an RGB LED the stage is a colour.
 * On a board with one LED it is dark, blinking or solid.
 *
 * The RGB pins are taken from the board header where it names them. For a
 * board it does not recognise, pass them at configure time:
 *
 *   cmake -DLED_RGB_R_PIN=18 -DLED_RGB_G_PIN=19 -DLED_RGB_B_PIN=20 ...
 *
 * Both Pimoroni Tiny boards wire the RGB LED to 3V3 and sink each channel
 * through its pin, so a low level lights it; LED_RGB_ACTIVE_LOW defaults to
 * that and can be overridden the same way. */
#if !defined(LED_RGB_R_PIN) && defined(TINY2350_LED_R_PIN)
#define LED_RGB_R_PIN           TINY2350_LED_R_PIN
#define LED_RGB_G_PIN           TINY2350_LED_G_PIN
#define LED_RGB_B_PIN           TINY2350_LED_B_PIN
#endif

#if !defined(LED_RGB_R_PIN) && defined(TINY2040_LED_R_PIN)
#define LED_RGB_R_PIN           TINY2040_LED_R_PIN
#define LED_RGB_G_PIN           TINY2040_LED_G_PIN
#define LED_RGB_B_PIN           TINY2040_LED_B_PIN
#endif

#if defined(LED_RGB_R_PIN) && defined(LED_RGB_G_PIN) && defined(LED_RGB_B_PIN)
#define LED_IS_RGB              1
#ifndef LED_RGB_ACTIVE_LOW
#define LED_RGB_ACTIVE_LOW      1
#endif
#else
#define LED_IS_RGB              0
#endif

/* A single LED may be wired either way round. The SDK board headers flag it
 * with PICO_DEFAULT_LED_PIN_INVERTED, but not all of them do: the Tiny 2040
 * header sets it and the Tiny 2350 header does not, although both LEDs are
 * active low. Pass -DPICO_DEFAULT_LED_PIN_INVERTED=1 for a board whose
 * header leaves it out. */
#if defined(PICO_DEFAULT_LED_PIN) && !defined(PICO_DEFAULT_LED_PIN_INVERTED)
#define PICO_DEFAULT_LED_PIN_INVERTED 0
#endif

#define LED_BLINK_MS            250

/* Defined with the clock, below; the LED needs it because steady or
 * blinking is what reports it. */
static bool clock_is_running(void);
static void connections_abort_all(void);

#if LED_IS_RGB

#define LED_RED                 0x1u
#define LED_GREEN               0x2u
#define LED_BLUE                0x4u

static void led_write_channel(uint pin, bool on) {
    gpio_put(pin, LED_RGB_ACTIVE_LOW ? !on : on);
}

static void led_show(uint8_t colour) {
    led_write_channel(LED_RGB_R_PIN, (colour & LED_RED) != 0);
    led_write_channel(LED_RGB_G_PIN, (colour & LED_GREEN) != 0);
    led_write_channel(LED_RGB_B_PIN, (colour & LED_BLUE) != 0);
}

static void led_init_channel(uint pin) {
    gpio_init(pin);
    gpio_set_dir(pin, GPIO_OUT);
}

/* Driven off explicitly: gpio_set_dir() leaves the output register at 0,
 * which on an active-low board is lit, and an LED on at boot reads as a
 * sign of life or of a link when it is neither */
static void led_init(void) {
    led_init_channel(LED_RGB_R_PIN);
    led_init_channel(LED_RGB_G_PIN);
    led_init_channel(LED_RGB_B_PIN);
    led_show(0);
}

/* Two independent things, on one LED: the colour is how far the network has
 * got, and steady against blinking is whether the clock is known. Those
 * really are independent, which a warm reboot demonstrates - the always-on
 * timer comes through it holding a good time while the network starts again
 * from nothing. */
static uint8_t led_stage_colour(stage_t s) {
    switch (s) {
        case STAGE_NO_LINK:        return LED_RED;
        case STAGE_WAITING_LEASE:  return LED_BLUE;
        case STAGE_SERVING:        return LED_GREEN;
        default:                   return 0;
    }
}

static void led_update(uint32_t now_ms) {
    bool on = clock_is_running() || ((now_ms / LED_BLINK_MS) & 1) == 0;

    led_show(on ? led_stage_colour(stage) : 0);
}

#else /* one LED, or none */

static void led_write(bool on) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_put(PICO_DEFAULT_LED_PIN, PICO_DEFAULT_LED_PIN_INVERTED ? !on : on);
#else
    (void) on;
#endif
}

static void led_init(void) {
#if defined(PICO_DEFAULT_LED_PIN)
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
#endif
    led_write(false);
}

/* Dark with no link, blinking while it works, solid once the clock is set */
static void led_update(uint32_t now_ms) {
    if (clock_is_running()) {
        led_write(true);                /* the clock is known: steady */
    } else if (stage == STAGE_NO_LINK) {
        led_write(false);               /* nothing doing: dark */
    } else {
        led_write(((now_ms / LED_BLINK_MS) & 1) == 0);
    }
}

#endif /* LED_IS_RGB */

/* ------------------------------------------------------------------------- */
/* The clock                                                                 */
/* ------------------------------------------------------------------------- */

/* The always-on timer is the RTC on RP2040 and the POWMAN timer on RP2350,
 * and pico_aon_timer is the same API over both. It keeps running through a
 * software reset and through dormant mode, which is what makes it the right
 * place to put a time fetched over the network: the board does not have to
 * ask again after every restart.
 *
 * Two contexts read and write it. SNTP sets it from the main loop, through
 * the lwIP timer that usb_ncm_lwip_poll() runs; the page builder and the
 * console read it from the same loop. They cannot overlap today, and the
 * mutex is here anyway, because the moment anything in this program moves
 * to the other core - the USB interrupt already can - an unprotected
 * 64-bit time would be read half-updated once in a while and be wrong by
 * decades when it was. */
auto_init_mutex(aon_timer_mutex);

/* Declared here as well as in http_lwipopts.h, which this file does not
 * include: that header is for the lwIP sources, and a definition with no
 * visible prototype is what -Wmissing-prototypes is for. */
void sntp_set_system_time_us(uint32_t sec, uint32_t us);
void sntp_get_system_time_us(uint32_t *sec, uint32_t *us);

/* Asked of the hardware every time, and never cached in a variable.
 *
 * This looks like a candidate for a static bool set once at start-up, and
 * that is exactly the bug it replaces.
 * The whole point of the always-on timer is that it survives a reset that
 * clears RAM, so a RAM flag saying whether it is running is guaranteed to
 * be wrong in the one case that matters: press the reset button and the
 * timer keeps counting while the flag comes back false, and the board
 * reports "clock not set yet" while holding the correct time.
 *
 * Whether it does survive is the chip's business and not this program's.
 * On RP2350 the POWMAN timer is in the always-on power domain and a
 * processor reset does not touch it. On RP2040 the always-on timer is the
 * RTC, which is not in such a domain, so expect the time to be gone. Both
 * answers come out of this one call, which is the other reason not to
 * second-guess it in software. */
static bool clock_is_running(void) {
    return aon_timer_is_running();
}

/* Starting the clock, which is not aon_timer_start() on RP2350 and wants
 * saying why.
 *
 * aon_timer_start() selects the crystal oscillator as the POWMAN timer's
 * tick source, which is a reasonable default for accuracy and the wrong
 * one for a clock meant to outlive anything. XOSC is not in the always-on
 * power domain: it stops whenever the switched core does, so the timer
 * stops with it. The low-power oscillator is in that domain - nominally
 * 32.768 kHz, less accurate, and still counting when everything else has
 * gone - and is what the always-on timer is for. */
static bool clock_start(const struct timespec *ts) {
#if HAS_POWMAN_TIMER
    powman_timer_set_1khz_tick_source_lposc();
    powman_timer_set_ms(timespec_to_ms(ts));
    powman_timer_start();
    return true;
#else
    return aon_timer_start(ts);
#endif
}

static void clock_print(void);

/* What the always-on timer holds, asked unconditionally and printed
 * whatever it says.
 *
 * Read directly rather than through aon_timer_get_time(), which reports
 * failure when the timer is not running and so cannot distinguish "never
 * set" from "set, and here is what it says". That distinction is the whole
 * question after a reset, and a counter that is holding a plausible time
 * while stopped is itself the useful finding. */
static void clock_report(void) {
#if HAS_POWMAN_TIMER
    struct timespec ts;
    struct tm tm;
    char when[40];
    uint64_t ms = powman_timer_get_ms();

    printf("aon timer             %s, raw %llu ms\n",
           clock_is_running() ? "running" : "stopped",
           (unsigned long long) ms);

    ts.tv_sec = (time_t) (ms / 1000);
    ts.tv_nsec = (long) (ms % 1000) * 1000000;

    if (pico_localtime_r(&ts.tv_sec, &tm) != NULL &&
        strftime(when, sizeof(when), "%Z %a %d %b %Y %H:%M:%S", &tm) > 0) {
        printf("  reads as            %s%s\n", when,
               ms < 1000000000ULL ? "  (not a real date - never set)" : "");
    }
#else
    /* RP2040: the RTC counts calendar fields rather than milliseconds, and
     * reading it while stopped returns nothing useful. */
    struct timespec ts;

    printf("aon timer (rtc)       %s\n", clock_is_running() ? "running" : "stopped");

    if (clock_is_running() && aon_timer_get_time(&ts)) {
        printf("  reads as            ");
        clock_print();
    }
#endif
}

#define AON_TIMER_WAIT_MS       10

/* Called by lwIP's SNTP client when a reply passes its checks; named in
 * http_lwipopts.h, which is why it is not static. */
void sntp_set_system_time_us(uint32_t sec, uint32_t us) {
    struct timespec ts;

    ts.tv_sec = (time_t) sec;
    ts.tv_nsec = (long) us * 1000;

    if (!clock_is_running()) {
        /* Nothing else can be reading a timer that is not running yet, so
         * this one case needs no mutex */
        if (clock_start(&ts)) {
            counters.time_updates++;
            counters.last_update_ms = to_ms_since_boot(get_absolute_time());
            ntp_first_update = true;
            ntp_adjustment_ms = 0;
            ntp_update_pending = true;
            ntp_last_update_at = (time_t) sec;
        }
        return;
    }

    if (mutex_enter_timeout_ms(&aon_timer_mutex, AON_TIMER_WAIT_MS)) {
        struct timespec before;

        /* Read before writing, so the console and the page can report how
         * far the clock moved. On an hourly poll that figure is the
         * board's drift over the hour, which is the only direct
         * measurement of the low-power oscillator's accuracy this program
         * can offer. */
        aon_timer_get_time(&before);
        aon_timer_set_time(&ts);
        mutex_exit(&aon_timer_mutex);

        ntp_adjustment_ms = ((int64_t) ts.tv_sec - (int64_t) before.tv_sec) * 1000
                          + ((int64_t) ts.tv_nsec - (int64_t) before.tv_nsec) / 1000000;
        ntp_first_update = false;
        ntp_update_pending = true;
        ntp_last_update_at = (time_t) sec;

        counters.time_updates++;
        counters.last_update_ms = to_ms_since_boot(get_absolute_time());
    } else {
        /* An hour until the next poll, and the clock is already close
         * enough; dropping this one is better than blocking the stack */
        counters.time_skipped++;
    }
}

/* Called by lwIP's SNTP client to work out the round trip, when
 * SNTP_COMP_ROUNDTRIP is on. Reached from the same context as everything
 * else, so it needs no mutex of its own. */
void sntp_get_system_time_us(uint32_t *sec, uint32_t *us) {
    struct timespec ts;

    if (!clock_is_running()) {
        *sec = 0;
        *us = 0;
        return;
    }

    aon_timer_get_time(&ts);
    *sec = (uint32_t) ts.tv_sec;
    *us = (uint32_t) (ts.tv_nsec / 1000);
}

/* For application code, which may well be on the other core */
static bool clock_read(struct timespec *ts) {
    bool read = false;

    if (!clock_is_running()) {
        return false;
    }

    if (mutex_enter_timeout_ms(&aon_timer_mutex, AON_TIMER_WAIT_MS)) {
        aon_timer_get_time(ts);
        mutex_exit(&aon_timer_mutex);
        read = true;
    }

    return read;
}

/* A timestamp that is always printable.
 *
 * The always-on timer when it is running, and time since boot when it is
 * not - which formats as 1 January 1970 plus however long this board has
 * been awake. That is not a real date and is not meant to look like one;
 * it is a clock that counts up, which is what is wanted beside a stage
 * that may sit still for half a minute. A line with no time on it at all
 * cannot be told from a line that was printed twice.
 *
 * Writes to 'out' and returns it, so it can be used inline in a printf. */
static const char *timestamp(char *out, size_t size) {
    struct timespec ts;
    struct tm tm;

    if (!clock_read(&ts)) {
        uint32_t since_boot_ms = to_ms_since_boot(get_absolute_time());

        ts.tv_sec = (time_t) (since_boot_ms / 1000);
        ts.tv_nsec = (long) (since_boot_ms % 1000) * 1000000;
    }

    if (pico_localtime_r(&ts.tv_sec, &tm) == NULL ||
        strftime(out, size, "%Z %a %d %b %Y %H:%M:%S", &tm) == 0) {
        snprintf(out, size, "(unformattable)");
    }

    return out;
}

/* lwIP's retransmission count, accumulated so that it only ever goes up.
 *
 * dhcp->tries counts attempts at the message currently in flight and is
 * reset when the client moves on - discover to request, request to a
 * renewal - so reporting it directly produced "attempt 3" followed by
 * "attempt 1", which is worse than no count at all. Here each reset is
 * folded into a running total first.
 *
 * Sampled from the main loop rather than when the status line is printed,
 * because a retransmission and a state change inside one five-second gap
 * would otherwise be missed and the total would quietly undercount. */
static void dhcp_attempts_track(void) {
#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
    const struct dhcp *dhcp = netif_dhcp_data(usb_ncm_lwip_netif());
    uint8_t tries = dhcp != NULL ? dhcp->tries : 0;

    if (tries < counters.dhcp_tries_now) {
        counters.dhcp_tries_earlier += counters.dhcp_tries_now;
    }

    counters.dhcp_tries_now = tries;
#endif
}

/* A lease that went away while the link stayed up.
 *
 * The library reports a lease arriving but not one going away, on the
 * grounds that an address of 0.0.0.0 can mean the client is still working
 * and the filtering belongs to the application. This is that filtering.
 * Without it the stage stays SERVING and the status light stays steady
 * green with no address - the one state in which the lights could tell a
 * lie - because the stage otherwise only falls back when the *link*
 * changes, and a host whose DHCP server stopped never drops the link.
 *
 * Normal renewal does not come through here: lwIP keeps the address across
 * a renew, so this fires only once the lease is genuinely gone. The same
 * test guards the library's own restart chaser, which is why the idiom
 * matches it. */
static void stage_track_lease_loss(void) {
#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
    if (stage != STAGE_SERVING) {
        return;
    }

    if (!ip4_addr_isany_val(*netif_ip4_addr(usb_ncm_lwip_netif()))) {
        return;
    }

    stage = STAGE_WAITING_LEASE;
    lease_reported = false;
    connections_abort_all();
#endif
}

/* One-based: the first request in flight is attempt 1, not attempt 0 */
static unsigned dhcp_attempts(void) {
    return counters.dhcp_tries_earlier + counters.dhcp_tries_now + 1u;
}

static void clock_print(void) {
    struct timespec ts;
    struct tm tm;
    char when[40];

    if (!clock_read(&ts)) {
        printf("clock not set yet\n");
        return;
    }

    /* The fields come out in local time if a time zone has been set, and in
     * UTC otherwise. Setting one is a single call and is left commented out
     * in main() rather than done here, because a board shipped with
     * somebody else's time zone compiled in is a trap. */
    pico_localtime_r(&ts.tv_sec, &tm);

    if (strftime(when, sizeof(when), "%Z %a %d %b %Y %H:%M:%S", &tm) > 0) {
        printf("%s\n", when);
    } else {
        printf("(the time would not format)\n");
    }
}

/* Seconds since a stamp taken from to_ms_since_boot(), or -1 if the thing
 * has not happened. Signed so that "never" is a value rather than a second
 * flag every caller has to carry. */
static int32_t seconds_since(uint32_t stamp_ms) {
    if (stamp_ms == 0) {
        return -1;
    }

    return (int32_t) ((to_ms_since_boot(get_absolute_time()) - stamp_ms) / 1000);
}

/* ------------------------------------------------------------------------- */
/* The chip temperature                                                      */
/* ------------------------------------------------------------------------- */

#if HTTP_TEMPERATURE

/*
 * Tenths of a degree, as an integer, and both halves of that are
 * deliberate.
 *
 * Integer because printing a float pulls the compiler's floating point
 * formatting into the image, which is a few kilobytes of flash for one
 * reading on a page that is otherwise all integers and strings. The
 * datasheet conversion is
 *
 *   T = 27 - (V - 0.706) / 0.001721
 *
 * which in millivolts and tenths of a degree is the expression below, with
 * the division done last so the rounding happens once.
 *
 * And a caveat, because the number looks more authoritative than it is:
 * this sensor is uncalibrated, the datasheets quote several degrees of
 * part-to-part variation, and it reads the die rather than the room - a
 * board that has been running will read some degrees above ambient. It is
 * on the page because it is nearly free and because a board that is
 * getting hot is worth seeing, not as a thermometer.
 *
 * adc_read() takes a couple of microseconds and does not block in any
 * sense that matters to the main loop. It is called once per page built,
 * not per loop.
 */
static int temperature_tenths(void) {
    uint16_t raw;
    int32_t mv;

    adc_select_input(ADC_TEMPERATURE_CHANNEL_NUM);
    raw = adc_read();

    /* 12-bit reading against a nominal 3.3 V reference */
    mv = ((int32_t) raw * 3300) / 4096;

    return (int) (270 - ((mv - 706) * 10000) / 17210);
}

static void temperature_init(void) {
    adc_init();
    adc_set_temp_sensor_enabled(true);
}

#else

static void temperature_init(void) {
}

#endif /* HTTP_TEMPERATURE */

/* ------------------------------------------------------------------------- */
/* The network                                                               */
/* ------------------------------------------------------------------------- */

static void sntp_begin(void) {
    /* Restarted rather than left alone when it is already running, which
     * is what a new lease calls for.
     *
     * The poll interval is an hour. A client that was already running and
     * is simply left to it will therefore not ask again for up to an hour
     * after the link comes back - so a board whose interface was disabled
     * and re-enabled sat waiting for a time indefinitely, looking stuck
     * while behaving exactly as configured. A new lease is also a new
     * network: the DNS server and any option 42 servers may have changed. */
    if (sntp_running) {
        sntp_stop();
        sntp_running = false;
    }

    /* Poll, not listen: the device asks, rather than waiting for a server
     * to broadcast. A server on the far side of the host's NAT would never
     * reach a listener anyway. */
    sntp_setoperatingmode(SNTP_OPMODE_POLL);

    /* Prefer whatever the lease carried in option 42, and fall back to
     * SNTP_SERVER_ADDRESS by name. Called before sntp_init() so that a
     * lease which carried servers is used from the first request. */
    sntp_servermode_dhcp(1);
    sntp_init();

    sntp_running = true;
}

/* ------------------------------------------------------------------------- */
/* The page                                                                  */
/* ------------------------------------------------------------------------- */

/*
 * Built into the connection's own buffer, in one pass, from values read at
 * that moment. The whole page is a snapshot: nothing on it is fetched
 * again while it is being sent, so the clock, the counters and the heap
 * figure all describe the same instant. Two browsers looking at once see
 * two snapshots, which is why each connection has its own buffer rather
 * than referring into a shared one - see http_server.h.
 *
 * No escaping anywhere, and that is a statement about the inputs rather
 * than an omission: every value here is a number or a string this program
 * produced, and nothing from the request reaches the page. The 404 page in
 * particular does not echo the path that was asked for, which is the one
 * place a request could have got onto a page.
 *
 * Minimal inline CSS and no external resources of any kind. Nothing is
 * fetched from a CDN, there is no favicon (the browser's request for one
 * gets a 404, which is correct and costs a few bytes), and there is no
 * JavaScript. A page that depended on any of those would look broken on a
 * device behind a NAT, and the breakage would look like a network fault.
 */

#define PAGE_STYLE \
    "body{font-family:sans-serif;margin:1em;max-width:46em;color:#111}" \
    "h1{font-size:1.2em;margin:0 0 .2em}" \
    "h2{font-size:1em;margin:1.2em 0 .3em;border-bottom:1px solid #ccc}" \
    "table{border-collapse:collapse;width:100%;font-size:.9em}" \
    "th{text-align:left;font-weight:normal;color:#555;width:13em;" \
    "padding:.15em .4em .15em 0;vertical-align:top}" \
    "td{padding:.15em 0;font-family:monospace}" \
    "p{font-size:.85em;color:#555}"

/* A dotted netmask as a prefix length. 255.255.255.0 is /24 to anyone who
 * reads these lines, and it fits beside the address instead of taking a
 * row of its own. */
static uint8_t netmask_prefix(const ip4_addr_t *netmask) {
    uint32_t bits = lwip_ntohl(ip4_addr_get_u32(netmask));
    uint8_t length = 0;

    while (bits & 0x80000000u) {
        length++;
        bits <<= 1;
    }

    return length;
}

/* One row of the table. Here rather than written out thirty times so that
 * changing how a row looks is one edit. */
static void page_row(http_response_t *response, const char *name, const char *value) {
    http_response_appendf(response, "<tr><th>%s<td>%s", name, value);
}

static void page_row_u32(http_response_t *response, const char *name, uint32_t value) {
    http_response_appendf(response, "<tr><th>%s<td>%lu", name, (unsigned long) value);
}

/* The clock, as the page's first and most prominent fact */
static void page_clock(http_response_t *response) {
    struct timespec ts;
    struct tm tm;
    char when[48];

    if (!clock_read(&ts)) {
        page_row(response, "clock", "not set - no NTP reply yet");
        return;
    }

    if (pico_localtime_r(&ts.tv_sec, &tm) == NULL ||
        strftime(when, sizeof(when), "%Z %a %d %b %Y %H:%M:%S", &tm) == 0) {
        page_row(response, "clock", "running, but would not format");
        return;
    }

    page_row(response, "clock", when);
}

/*
 * Where the time came from, which is a separate claim from whether the
 * clock is running. A page that said
 * "set from NTP" would go on saying it after a restart in which the time
 * came out of the always-on timer and no server was reached at all.
 *
 * So: a reply on this run is reported with the time of day it arrived and
 * how long ago that was, and a clock that predates this run is named as
 * such.
 */
static void page_clock_source(http_response_t *response) {
    struct tm tm;
    char at[32];

    if (!clock_is_running()) {
        page_row(response, "clock set by", "nothing yet");
        return;
    }

    if (ntp_last_update_at == 0) {
        page_row(response, "clock set by",
                 "a run before this one - it came through a restart in the "
                 "always-on timer, and no server has been reached since");
        return;
    }

    if (pico_localtime_r(&ntp_last_update_at, &tm) == NULL ||
        strftime(at, sizeof(at), "%H:%M:%S", &tm) == 0) {
        snprintf(at, sizeof(at), "(unformattable)");
    }

    http_response_appendf(response,
                          "<tr><th>clock set by<td>NTP at %s, %lds ago",
                          at, (long) seconds_since(counters.last_update_ms));

    if (!ntp_first_update) {
        http_response_appendf(response, " (last adjustment %+lldms)",
                              (long long) ntp_adjustment_ms);
    }
}

static void page_uptime(http_response_t *response) {
    uint32_t seconds = to_ms_since_boot(get_absolute_time()) / 1000u;

    http_response_appendf(response, "<tr><th>uptime<td>%lud %02luh %02lum %02lus",
                          (unsigned long) (seconds / 86400u),
                          (unsigned long) ((seconds / 3600u) % 24u),
                          (unsigned long) ((seconds / 60u) % 60u),
                          (unsigned long) (seconds % 60u));
}

static void page_board(http_response_t *response) {
    const uint8_t *mac = usb_ncm_get_mac_address(&net);
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));

    page_row(response, "board unique id", board_id);
    http_response_appendf(response, "<tr><th>MAC (host side)<td>%02X:%02X:%02X:%02X:%02X:%02X",
                          mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    page_row(response, "chip", CHIP_NAME " (" AON_TIMER_NAME " always-on timer)");
    page_row(response, "board header", PICO_BOARD);
    page_row(response, "build", BUILD_UF2_VERSION " (" BUILD_GIT_HASH "), built "
                                __DATE__ " " __TIME__);
    page_row(response, "Pico SDK", PICO_SDK_VERSION_STRING);
    page_row(response, "lwIP", LWIP_VERSION_STRING);
    http_response_appendf(response, "<tr><th>USB interrupt<td>core %u",
                          usb_device_get_irq_core());

#if HTTP_TEMPERATURE
    {
        int tenths = temperature_tenths();

        /* Printed with its caveat beside it rather than as a bare figure -
         * see temperature_tenths() */
        http_response_appendf(response,
                              "<tr><th>chip die temperature<td>%d.%d &deg;C "
                              "(uncalibrated)",
                              tenths / 10, tenths < 0 ? -(tenths % 10) : tenths % 10);
    }
#endif
}

static void page_lease(http_response_t *response) {
    const struct netif *netif = usb_ncm_lwip_netif();
    const ip_addr_t *dns = dns_getserver(0);
    char scratch[24];

    if (netif == NULL) {
        page_row(response, "address", "no interface");
        return;
    }

    http_response_appendf(response, "<tr><th>address<td>%s/%u",
                          ip4addr_ntoa_r(netif_ip4_addr(netif), scratch, sizeof(scratch)),
                          (unsigned) netmask_prefix(netif_ip4_netmask(netif)));

    page_row(response, "gateway",
             ip4addr_ntoa_r(netif_ip4_gw(netif), scratch, sizeof(scratch)));

    if (dns != NULL && !ip_addr_isany(dns)) {
        page_row(response, "dns",
                 ip4addr_ntoa_r(ip_2_ip4(dns), scratch, sizeof(scratch)));
    } else {
        page_row(response, "dns", "none in the lease");
    }

    page_row(response, "link", usb_ncm_lwip_link_up() ? "up" : "down");
}

static void page_counters(http_response_t *response) {
    const http_stats_t *http = http_stats();

    http_response_appendf(response, "<tr><th>frames in / out<td>%lu / %lu",
                          (unsigned long) usb_ncm_frames_received(&net),
                          (unsigned long) usb_ncm_frames_sent(&net));
    http_response_appendf(response, "<tr><th>to stack / dropped<td>%lu / %lu%s",
                          (unsigned long) usb_ncm_lwip_frames_to_stack(),
                          (unsigned long) usb_ncm_lwip_frames_dropped(),
                          usb_ncm_lwip_frames_dropped() == 0
                              ? "" : " &larr; raise PBUF_POOL_SIZE");
    page_row_u32(response, "transmit refused", usb_ncm_lwip_transmit_refused());
    page_row_u32(response, "ipv6 discarded", usb_ncm_lwip_frames_ipv6_discarded());
    http_response_appendf(response, "<tr><th>frames filtered<td>%lu (host filter 0x%02X)",
                          (unsigned long) usb_ncm_frames_filtered(&net),
                          usb_ncm_packet_filter(&net));
    page_row_u32(response, "bus resets", usb_device_get_stats()->bus_resets);

#if LWIP_STATS && MEM_STATS
    http_response_appendf(response, "<tr><th>lwIP heap<td>%u of %u bytes used, %u errors",
                          (unsigned) lwip_stats.mem.max, (unsigned) MEM_SIZE,
                          (unsigned) lwip_stats.mem.err);
#endif

    http_response_appendf(response, "<tr><th>http connections<td>%lu accepted, "
                                    "%lu refused, %u of %u slots busy",
                          (unsigned long) http->accepted,
                          (unsigned long) http->refused,
                          http_conn_in_use(), (unsigned) HTTP_MAX_CONNECTIONS);
    http_response_appendf(response, "<tr><th>http requests<td>%lu, %lu pages, "
                                    "%lu not found, %lu not allowed",
                          (unsigned long) http->requests,
                          (unsigned long) http->pages,
                          (unsigned long) http->not_found,
                          (unsigned long) http->not_allowed);
    http_response_appendf(response, "<tr><th>http page size<td>%u of %u bytes"
                                    ", %lu truncated",
                          (unsigned) http->largest_page, (unsigned) HTTP_BODY_MAX,
                          (unsigned long) http->truncated_pages);
    http_response_appendf(response, "<tr><th>http write retries<td>%lu"
                                    " (tcp_write said ERR_MEM)",
                          (unsigned long) http->write_retries);
    http_response_appendf(response, "<tr><th>http closed early<td>%lu idle, "
                                    "%lu peer vanished",
                          (unsigned long) http->idle_closed,
                          (unsigned long) http->peer_gone);
}

static void build_page(http_response_t *response) {
    http_response_append(response, "<!DOCTYPE html><html lang=\"en\"><head>"
                                   "<meta charset=\"utf-8\">"
                                   "<meta name=\"viewport\" content=\""
                                   "width=device-width,initial-scale=1\">");

#if HTTP_REFRESH_SECONDS > 0
    http_response_appendf(response, "<meta http-equiv=\"refresh\" content=\"%u\">",
                          (unsigned) HTTP_REFRESH_SECONDS);
#endif

    http_response_append(response, "<title>Pico USB Ethernet</title><style>"
                                   PAGE_STYLE "</style></head><body>");

    http_response_append(response, "<h1>Pico USB Ethernet (ncm_http)</h1>");
    http_response_append(response, "<h2>Clock</h2><table>");
    page_clock(response);
    page_clock_source(response);
    page_uptime(response);
    http_response_append(response, "</table><h2>Board</h2><table>");
    page_board(response);
    http_response_append(response, "</table><h2>Lease</h2><table>");
    page_lease(response);
    http_response_append(response, "</table><h2>Counters</h2><table>");
    page_counters(response);
    http_response_append(response, "</table>");

#if HTTP_REFRESH_SECONDS > 0
    http_response_appendf(response, "<p>This page reloads every %u seconds. ",
                          (unsigned) HTTP_REFRESH_SECONDS);
#else
    http_response_append(response, "<p>");
#endif

    http_response_append(response,
                         "Served by lib_pico_usb over CDC/NCM with lwIP; "
                         "nothing on this page is cached and no part of it is "
                         "fetched from anywhere else.</p></body></html>");
}

/*
 * The short page a 404, a 405 or a 414 gets.
 *
 * Deliberately not an echo of what was asked for. A 404 that repeats the
 * path puts request bytes on a page, which is a habit worth not having even
 * on a device with one route.
 *
 * And built with http_response_append() rather than one
 * http_response_appendf(), which is not a style preference. PAGE_STYLE is
 * CSS and CSS contains "width:100%": through a format string that is a "%;"
 * conversion specifier, which is undefined behaviour and would have put
 * whatever was on the stack into the page. It was written as a single
 * appendf() first and arm-none-eabi-gcc built it without a word;
 * test/syntax_check.sh caught it, because clang's -Wformat looks through the
 * macro. Nothing else would have found it - the host tests do not build this
 * file, and the page it corrupts is the one nobody looks at until something
 * is already wrong.
 *
 * So: never put PAGE_STYLE, or any other text with a % in it, in a format
 * argument.
 */
static void build_error_page(http_response_t *response, http_route_t route) {
    const char *status = http_route_status(route);

    http_response_append(response, "<!DOCTYPE html><html lang=\"en\"><head>"
                                   "<meta charset=\"utf-8\"><title>");
    http_response_append(response, status);
    http_response_append(response, "</title><style>" PAGE_STYLE
                                   "</style></head><body><h1>");
    http_response_append(response, status);
    http_response_append(response, "</h1><p>This device serves one page, at "
                                   "<a href=\"/\">/</a>.</p></body></html>");
}

/* ------------------------------------------------------------------------- */
/* The HTTP server over lwIP's raw TCP API                                   */
/* ------------------------------------------------------------------------- */

/*
 * lwIP's raw callback API, which is the only one available under NO_SYS=1:
 * the sockets and netconn APIs need threads. Every callback here runs from
 * inside usb_ncm_lwip_poll(), on the main loop, which is the one context
 * lwIP may be called from.
 *
 * Each connection's state lives in a slot from http_server.c, reached
 * through tcp_arg(). The pcb is kept in the slot as well, so that the link
 * going down can abort connections the callbacks have not heard about.
 */

static struct tcp_pcb *listener;

static err_t pump_response(http_conn_t *conn, struct tcp_pcb *pcb);

/* Hand the pcb back to lwIP with no callbacks pointing at a slot that is
 * about to be reused. Every exit from a connection goes through here, which
 * is the whole of the cleanup discipline: a stale tcp_recv() pointing at a
 * freed slot is the bug this prevents and it would be a memorable one. */
static void connection_detach(struct tcp_pcb *pcb) {
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_sent(pcb, NULL);
    tcp_err(pcb, NULL);
    tcp_poll(pcb, NULL, 0);
}

/* ERR_OK if the connection was closed, ERR_ABRT if it had to be aborted -
 * and the caller must pass that back to lwIP rather than its own ERR_OK.
 *
 * tcp_close() can fail for want of memory, in which case aborting is right:
 * the slot has already been given back and nothing may be left referring to
 * it. But tcp_abort() frees the pcb, and lwIP only knows that happened if
 * the callback returns ERR_ABRT. Its own sources say so twice:
 *
 *   tcp_in.c, after the sent callback:
 *       if (err == ERR_ABRT) { goto aborted; }
 *     and otherwise it goes on to use the pcb.
 *
 *   tcp.c, after the poll callback:
 *       if err == ERR_ABRT, 'prev' is already deallocated
 *       if (err == ERR_OK) { tcp_output(prev); }
 *
 * So a callback that aborts and then returns ERR_OK hands lwIP a freed
 * pointer. It only happens under memory pressure, which is when several
 * connections are open and MEM_SIZE is tight - rare, reachable, and the
 * resulting fault would appear minutes later with nothing to connect it to.
 * Returning the right value costs one enum. */
static err_t connection_close(http_conn_t *conn, struct tcp_pcb *pcb) {
    connection_detach(pcb);
    http_conn_release(conn);

    if (tcp_close(pcb) != ERR_OK) {
        http_stats()->close_aborted++;
        tcp_abort(pcb);

        return ERR_ABRT;
    }

    return ERR_OK;
}

static void connection_abort(http_conn_t *conn, struct tcp_pcb *pcb) {
    connection_detach(pcb);
    http_conn_release(conn);
    tcp_abort(pcb);
}

/* Build the answer to a request that has arrived in full. One place, so
 * that the counters and the routing cannot disagree. */
static void answer_request(http_conn_t *conn) {
    http_route_t route = http_route(&conn->request);
    bool head_only = conn->request.method == HTTP_METHOD_HEAD;

    http_stats_count_route(route);
    http_response_reset(&conn->response);

    if (route == HTTP_ROUTE_PAGE) {
        build_page(&conn->response);
    } else {
        build_error_page(&conn->response, route);
    }

    if (conn->response.body_length > http_stats()->largest_page) {
        http_stats()->largest_page = conn->response.body_length;
    }

    if (conn->response.body_truncated) {
        /* Reported rather than hidden. A truncated page still parses -
         * browsers are forgiving about a missing </body> - so without a
         * counter this would be a page that quietly loses its last rows
         * and nothing would ever say why. HTTP_BODY_MAX is the dial. */
        http_stats()->truncated_pages++;
    }

    http_response_finish(&conn->response, route, "text/html; charset=utf-8", head_only);
    conn->answered = true;

    if (!first_request_reported) {
        first_request_reported = true;
    }
}

/*
 * Push as much of the response as lwIP will take, and stop cleanly when it
 * will not take any more.
 *
 * This is the function that handles two of the cases this example exists to
 * demonstrate:
 *
 *   A response too large for one tcp_write(). tcp_sndbuf() says how much
 *   room there is, which is TCP_SND_BUF less whatever is unacknowledged,
 *   and for a page bigger than that the loop simply runs out of room and
 *   returns. The sent callback - lwIP telling us the far end acknowledged
 *   something, so there is room again - calls straight back in here, and
 *   that is what carries the rest of the page out. The position is in the
 *   response, not in a local, which is what makes resuming possible at all.
 *
 *   tcp_write() returning ERR_MEM. It means the heap or the segment pool is
 *   momentarily exhausted and nothing was queued - not that the connection
 *   is broken. So the position is not advanced, the attempt is counted, and
 *   the loop stops; the poll callback comes round in about a second and
 *   tries the same bytes again. Treating ERR_MEM as an error would abort a
 *   connection that was about to work, and the symptom would be a page that
 *   loads nine times out of ten.
 *
 * HTTP_WRITE_CHUNK_MAX caps how much goes into one call. TCP_MSS by
 * default, which is all a segment can carry anyway; setting it small -
 * -DHTTP_WRITE_CHUNK_MAX=256 - forces the multi-write and sent-callback
 * path to be taken on every page, which is how to see it work on a bench
 * rather than hope it does under load.
 */
static err_t pump_response(http_conn_t *conn, struct tcp_pcb *pcb) {
    bool wrote_something = false;

    if (!conn->answered) {
        return ERR_OK;
    }

    while (!http_response_all_written(&conn->response)) {
        uint16_t room = tcp_sndbuf(pcb);
        const char *chunk;
        uint16_t length;
        err_t error;

        if (room == 0) {
            break;                      /* the sent callback will be back */
        }

        if (room > HTTP_WRITE_CHUNK_MAX) {
            room = HTTP_WRITE_CHUNK_MAX;
        }

        chunk = http_response_chunk(&conn->response, room, &length);

        if (chunk == NULL || length == 0) {
            break;
        }

        /* TCP_WRITE_FLAG_COPY, and it is a choice rather than a habit.
         *
         * The bytes are in the connection's own slot and that slot lives
         * until the response is acknowledged, so a zero-copy write would
         * be correct as far as lifetime goes and would save the copy out
         * of MEM_SIZE. What it would not survive is the slot being reused:
         * an abort path that gave the slot back while lwIP still held a
         * pointer into it would have the next connection's page overwrite
         * the segments of the last one, intermittently and invisibly.
         * Copying costs MEM_SIZE and buys a cleanup rule - "the slot is
         * free the moment nothing is listening" - that fits in a sentence.
         * See docs/DESIGN.md on buffer ownership. */
        error = tcp_write(pcb, chunk, length, TCP_WRITE_FLAG_COPY);

        if (error == ERR_MEM) {
            http_stats()->write_retries++;
            break;
        }

        if (error != ERR_OK) {
            connection_abort(conn, pcb);
            return ERR_ABRT;
        }

        http_response_wrote(&conn->response, length);
        http_stats()->bytes_sent += length;
        wrote_something = true;
    }

    if (wrote_something) {
        /* Ask lwIP to send what has been queued rather than wait for more.
         * Without this the last segment of a page can sit in the queue
         * until something else prompts it, which on a page that then waits
         * for the browser to ask again is a stall. */
        tcp_output(pcb);
    }

    /* Closed on acknowledgement, not on having written: lwIP copies the
     * data and sends it afterwards, so closing when sent == total would
     * discard the tail of the page. Connection: close is what the response
     * header promised, and this is where it happens. */
    if (http_response_all_written(&conn->response)
        && http_response_all_acked(&conn->response)) {
        return connection_close(conn, pcb);
    }

    return ERR_OK;
}

/* lwIP has acknowledged some of what we wrote, so there is room for more */
static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len) {
    http_conn_t *conn = (http_conn_t *) arg;

    if (conn == NULL || !conn->in_use) {
        return ERR_OK;
    }

    conn->active_ms = to_ms_since_boot(get_absolute_time());
    http_response_acked(&conn->response, len);

    return pump_response(conn, pcb);
}

/*
 * Received bytes, or the far end closing.
 *
 * A NULL pbuf is the client having sent its FIN. That is the ordinary end
 * of a request - a browser often shuts down its half of the connection as
 * soon as it has finished sending the request - so it is not by itself a
 * reason to stop: there may be a page still going out, and lwIP will keep
 * sending it. What it does mean is that nothing more will arrive, so a
 * request that is still incomplete never will be, and the connection is
 * finished with.
 */
static err_t on_received(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    http_conn_t *conn = (http_conn_t *) arg;
    uint16_t offset = 0;

    if (conn == NULL || !conn->in_use) {
        /* A slot already given back. Nothing to do but free the data and
         * let go of the connection. */
        if (p != NULL) {
            tcp_recved(pcb, p->tot_len);
            pbuf_free(p);
        }

        return ERR_OK;
    }

    if (err != ERR_OK) {
        if (p != NULL) {
            pbuf_free(p);
        }

        http_stats()->peer_gone++;
        connection_abort(conn, pcb);

        return ERR_ABRT;
    }

    if (p == NULL) {
        if (conn->answered && !http_response_all_acked(&conn->response)) {
            /* Half-closed with a page still in flight, which is normal.
             * Keep sending; the acknowledgements still come. */
            return pump_response(conn, pcb);
        }

        if (!conn->answered) {
            /* Gone before a complete request arrived. Counted, because a
             * climbing figure here is a client or a link problem and not
             * this program's doing. */
            http_stats()->peer_gone++;
        }

        return connection_close(conn, pcb);
    }

    conn->active_ms = to_ms_since_boot(get_absolute_time());

    /*
     * Fed to the parser in pieces, straight out of the pbuf chain.
     *
     * This is the "request arriving in several segments" case, and it is
     * handled by the parser being incremental rather than by anything
     * here: http_request_feed() keeps its state in the slot, so a request
     * split anywhere - including between the CR and the LF of the blank
     * line that ends it - reads the same as one that arrived whole. The
     * loop below exists only because a pbuf may be a chain, which is a
     * different thing from a request being split.
     */
    while (offset < p->tot_len) {
        uint8_t buf[256];
        uint16_t want = (uint16_t) (p->tot_len - offset);
        uint16_t got;

        if (want > sizeof(buf)) {
            want = (uint16_t) sizeof(buf);
        }

        got = pbuf_copy_partial(p, buf, want, offset);

        if (got == 0) {
            break;
        }

        if (!conn->answered) {
            http_request_feed(&conn->request, buf, got);
        }

        offset = (uint16_t) (offset + got);
    }

    /* Told to lwIP as consumed only once it has been handed over:
     * tcp_recved() is what reopens the receive window. */
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);

    if (conn->request.complete && !conn->answered) {
        answer_request(conn);
    }

    return pump_response(conn, pcb);
}

/*
 * The connection is gone and lwIP has already freed the pcb, so there is
 * nothing to close here - only a slot to give back. Calling any tcp_*
 * function on the pcb from this callback is a use-after-free, which is the
 * reason this function is three lines and does not share the close path.
 *
 * This is the "client disconnects mid-response" case as lwIP reports it
 * when the client did something abrupt - pulled the cable, killed the
 * browser, or sent a reset.
 */
static void on_error(void *arg, err_t err) {
    http_conn_t *conn = (http_conn_t *) arg;

    (void) err;

    if (conn == NULL || !conn->in_use) {
        return;
    }

    if (!conn->answered || !http_response_all_acked(&conn->response)) {
        http_stats()->peer_gone++;
    }

    http_conn_release(conn);
}

/* Every second or so per the interval given to tcp_poll(). Two jobs: keep
 * output moving when neither a receive nor an acknowledgement has happened
 * to prompt it - which is also how an ERR_MEM retry gets its next attempt
 * - and close a connection that has gone quiet. */
static err_t on_poll(void *arg, struct tcp_pcb *pcb) {
    http_conn_t *conn = (http_conn_t *) arg;
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    if (conn == NULL || !conn->in_use) {
        return ERR_OK;
    }

    if (http_conn_is_idle(conn, now_ms, HTTP_IDLE_TIMEOUT_MS)) {
        http_stats()->idle_closed++;
        connection_abort(conn, pcb);

        return ERR_ABRT;
    }

    return pump_response(conn, pcb);
}

/*
 * A new connection, which is where "more than one at a time" is decided.
 *
 * A browser opens several sockets for one page - the page, then
 * /favicon.ico, and often a third it never uses - so a one-connection
 * listener will not do. Each gets a slot with its own request and response
 * buffers.
 *
 * When they are all busy the connection is aborted rather than queued or
 * answered with a 503. There is nowhere to build a 503 either: the slot is
 * the buffer. tcp_abort() rather than a polite close, so a browser finds
 * out at once and retries, which is what it does; and counted, so that a
 * climbing refused figure says HTTP_MAX_CONNECTIONS is too small for
 * whatever is browsing rather than leaving it to be guessed at.
 */
static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    http_conn_t *conn;

    (void) arg;

    if (pcb == NULL || err != ERR_OK) {
        return ERR_VAL;
    }

    conn = http_conn_acquire(to_ms_since_boot(get_absolute_time()));

    if (conn == NULL) {
        tcp_abort(pcb);

        return ERR_ABRT;
    }

    conn->transport = pcb;

    tcp_arg(pcb, conn);
    tcp_recv(pcb, on_received);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_error);
    tcp_poll(pcb, on_poll, 2);          /* 2 coarse ticks, about a second */

    /* Nagle off. The response goes out in one or two writes and the last
     * one is usually a part segment; waiting to fill it would add a
     * visible delay to the end of every page, which on a page that
     * refreshes itself is a delay on every refresh. */
    tcp_nagle_disable(pcb);

    return ERR_OK;
}

static bool listener_start(void) {
    struct tcp_pcb *pcb = tcp_new();

    if (pcb == NULL) {
        return false;
    }

    /* IP4_ADDR_ANY rather than the address from the lease: the listener is
     * opened once, at start-up, and the device's address arrives seconds
     * later and changes again whenever the host moves it to another
     * network. Binding to the address would mean rebinding on every lease,
     * which is a second thing to get wrong for no gain on a device with
     * one interface. */
    if (tcp_bind(pcb, IP4_ADDR_ANY, HTTP_PORT) != ERR_OK) {
        tcp_close(pcb);
        return false;
    }

    /* A backlog, which a single-session listener does not need: a
     * browser's two or three SYNs arrive together and the one being
     * accepted must not cause the others to be refused. */
    listener = tcp_listen_with_backlog(pcb, HTTP_MAX_CONNECTIONS);

    if (listener == NULL) {
        tcp_close(pcb);
        return false;
    }

    tcp_accept(listener, on_accept);

    return true;
}

/* Every connection, gone. The link going down means the host has taken the
 * interface away, and a connection over it cannot be resumed - the far end
 * is on the other side of an adapter that no longer exists. Aborted
 * individually through the pcb kept in each slot, because lwIP will not
 * otherwise hear about it and the slots would stay busy for ever. */
static void connections_abort_all(void) {
    unsigned i;

    for (i = 0; i < HTTP_MAX_CONNECTIONS; i++) {
        http_conn_t *conn = http_conn_slot(i);

        if (conn == NULL || !conn->in_use) {
            continue;
        }

        if (conn->transport != NULL) {
            connection_detach((struct tcp_pcb *) conn->transport);
            tcp_abort((struct tcp_pcb *) conn->transport);
        }

        http_conn_release(conn);
    }
}

/* ------------------------------------------------------------------------- */
/* Network events                                                            */
/* ------------------------------------------------------------------------- */

/* ------------------------------------------------------------------------- */
/* mDNS                                                                      */
/* ------------------------------------------------------------------------- */

/* So the page can be reached at http://rp2350.local/ rather than at an
 * address nobody can guess. See HTTP_MDNS_NAME in CMakeLists.txt for why
 * the name is short and fixed, and the IGMP note in http_lwipopts.h for
 * what it costs. */

#if HTTP_MDNS

/* How many alternative names to try. Each conflict costs a probe cycle, and
 * a host with nine of these attached has a naming problem that one more
 * digit will not solve. */
#define MDNS_MAX_RENAMES        8

/* The name in use, which is HTTP_MDNS_NAME until a conflict changes it.
 * Room for the configured name, a hyphen, two digits and a terminator. */
static char mdns_name[sizeof(HTTP_MDNS_NAME) + 4];
static uint8_t mdns_renames;
static s8_t mdns_service_slot = -1;
static bool mdns_off;

static void mdns_choose_name(unsigned attempt) {
    if (attempt == 0) {
        snprintf(mdns_name, sizeof(mdns_name), "%s", HTTP_MDNS_NAME);
    } else {
        snprintf(mdns_name, sizeof(mdns_name), "%s-%u", HTTP_MDNS_NAME, attempt + 1);
    }
}

/* lwIP reports a name conflict and then stops: it cancels the probe timer,
 * calls this, and leaves the responder off for the interface. Its own
 * source carries a "TODO: rename and call restart if no
 * mdns_name_result_cb was set", so renaming is the application's job and
 * not a refinement - without it a second board on one host answers to
 * nothing at all.
 *
 * Both the host name and the service instance name are renamed, because
 * they are the same string here and a second identical board collides on
 * both. mdns_resp_rename_netif() re-probes on its own, so there is no
 * restart to call. */
static void on_mdns_conflict(struct netif *netif, u8_t result, s8_t slot) {
    (void) slot;

    if (result == MDNS_PROBING_SUCCESSFUL) {
        return;
    }

    if (++mdns_renames > MDNS_MAX_RENAMES) {
        mdns_off = true;
        return;
    }

    mdns_choose_name(mdns_renames);

    if (mdns_resp_rename_netif(netif, mdns_name) != ERR_OK) {
        mdns_off = true;
        return;
    }

    if (mdns_service_slot >= 0) {
        mdns_resp_rename_service(netif, (u8_t) mdns_service_slot, mdns_name);
    }
}

/* After usb_ncm_lwip_init(), because it needs lwIP started and the
 * interface added. The address does not have to be known yet: the responder
 * answers with whatever the interface holds when a query arrives, which is
 * why mdns_announce() below is a separate step. */
static void mdns_begin(void) {
    struct netif *netif = usb_ncm_lwip_netif();

    mdns_choose_name(0);

    mdns_resp_init();
    mdns_resp_register_name_result_cb(on_mdns_conflict);

    if (mdns_resp_add_netif(netif, mdns_name) != ERR_OK) {
        mdns_off = true;
        return;
    }

    /* The _http._tcp record is what puts the device in Finder's Network
     * list and in a Bonjour browser. Losing it is not fatal - the name
     * still resolves and the page still loads - so the slot is recorded
     * rather than checked. */
    mdns_service_slot = mdns_resp_add_service(netif, mdns_name, "_http",
                                              DNSSD_PROTO_TCP, HTTP_PORT,
                                              NULL, NULL);
}

/* On a new lease, because the records carry the address and the one probed
 * at startup was either nothing or the address of a lease since lost.
 * lwIP ignores this while the responder is still probing, so it is safe to
 * call whenever the address changes. */
static void mdns_announce(void) {
    if (mdns_off) {
        return;
    }

    mdns_resp_announce(usb_ncm_lwip_netif());
}

static const char *mdns_url_name(void) {
    return mdns_off ? NULL : mdns_name;
}

#else

static void mdns_begin(void) {
}

static void mdns_announce(void) {
}

static const char *mdns_url_name(void) {
    return NULL;
}

#endif /* HTTP_MDNS */

static void on_link_changed(bool up, void *context) {
    (void) context;

    link_up = up;
    link_reported = false;

    if (up) {
        stage = STAGE_WAITING_LEASE;

        counters.link_up_ms = to_ms_since_boot(get_absolute_time());
        counters.last_frame_ms = 0;
        counters.dhcp_tries_earlier = 0;
        counters.dhcp_tries_now = 0;
    } else {
        /* The lease goes with the link, and so do the connections; the
         * clock does not, so a time already fetched stays good and the
         * stage only falls back as far as the network. */
        stage = STAGE_NO_LINK;
        lease_reported = true;
        connections_abort_all();
    }
}

static void on_dhcp_bound(const struct netif *netif, void *context) {
    (void) netif;
    (void) context;

    lease_reported = false;
    stage = STAGE_SERVING;

    /* Only now: SNTP resolving a name needs the DNS server the lease
     * carried, and asking before there is a route gets one wasted request
     * and a backed-off retry. */
    sntp_begin();

    /* The mDNS records carry the address, so a new lease has to be
     * announced or the name resolves to the old one */
    mdns_announce();
}

static bool claim_frame(const uint8_t *frame, uint16_t len, void *context) {
    (void) frame;
    (void) len;
    (void) context;

    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    counters.frames++;

    /* The longest silence that turned out to be nothing: reported, with no
     * threshold set from it, after three wrong guesses at one. */
    if (counters.last_frame_ms != 0) {
        uint32_t gap_ms = now_ms - counters.last_frame_ms;

        if (gap_ms > counters.longest_gap_ms) {
            counters.longest_gap_ms = gap_ms;
        }
    }

    counters.last_frame_ms = now_ms;

    /* Nothing is claimed: everything this example cares about is IPv4 and
     * belongs to lwIP. */
    return false;
}

/* ------------------------------------------------------------------------- */
/* Console                                                                   */
/* ------------------------------------------------------------------------- */

static void print_when(void) {
    char when[40];

    printf("%s  ", timestamp(when, sizeof(when)));
}

static void print_ip(const ip4_addr_t *address) {
    printf("%u.%u.%u.%u",
           (unsigned) ip4_addr1(address), (unsigned) ip4_addr2(address),
           (unsigned) ip4_addr3(address), (unsigned) ip4_addr4(address));
}

static const char *stage_name(void) {
    switch (stage) {
        case STAGE_NO_LINK:       return "waiting for the host to bring the interface up";
        case STAGE_WAITING_LEASE: return "asking for an address";
        case STAGE_SERVING:       return "addressed";
        default:                  return "?";
    }
}

/* The time of day an NTP reply was last accepted, as HH:MM:SS, or NULL if
 * there has not been one on this run. A wall-clock time rather than an age
 * because an age changes every second, which would defeat the only-print-
 * on-change rule below. */
static const char *ntp_update_time(char *out, size_t size) {
    struct tm tm;

    if (ntp_last_update_at == 0) {
        return NULL;
    }

    if (pico_localtime_r(&ntp_last_update_at, &tm) == NULL ||
        strftime(out, size, "%H:%M:%S", &tm) == 0) {
        return NULL;
    }

    return out;
}

/* Appends to a buffer, keeping the offset and never running off the end */
static void append_text(char *out, size_t size, size_t *used, const char *text) {
    while (*text != '\0' && *used + 1 < size) {
        out[(*used)++] = *text++;
    }

    out[*used] = '\0';
}

/* The status line, composed rather than printed, so that it can be
 * compared with the one before it and printed only when it has changed.
 *
 * What is deliberately NOT on it: the request and connection counts. A
 * browser left on the page reloads every five seconds, so a line carrying
 * the request count would differ every time it was composed and the
 * only-on-change rule would print a line every five seconds for as long as
 * the page was open. The counters screen has them, and the URL - which is
 * what someone reading this console actually wants - is here. */
/* ", board temp 31.3C", or nothing when there is no reading to show */
static void append_temperature(char *out, size_t size, size_t *used,
                               const char *temperature) {
    if (temperature == NULL) {
        return;
    }

    append_text(out, size, used, ", board temp ");
    append_text(out, size, used, temperature);
    append_text(out, size, used, "C");
}

/* temperature is a formatted reading, or NULL to leave it out. Composed
 * both ways on purpose: see print_status() for why the reading must not
 * reach the comparison. */
static void compose_status(char *out, size_t size, const char *temperature) {
    char scratch[64];
    size_t used = 0;

    out[0] = '\0';

    append_text(out, size, &used, "Pico IP ");

    if (stage == STAGE_SERVING) {
        const char *address = ip4addr_ntoa_r(netif_ip4_addr(usb_ncm_lwip_netif()),
                                             scratch, sizeof(scratch));

        append_text(out, size, &used, address);
        append_text(out, size, &used, " - browse to http://");
        append_text(out, size, &used, address);

        if (HTTP_PORT != 80) {
            snprintf(scratch, sizeof(scratch), ":%u", (unsigned) HTTP_PORT);
            append_text(out, size, &used, scratch);
        }

        append_text(out, size, &used, "/");
    } else {
        append_text(out, size, &used, "unknown");
    }

    if (stage == STAGE_NO_LINK) {
        append_text(out, size, &used, " - waiting for the host to bring the interface up");
    }

    if (stage == STAGE_WAITING_LEASE) {
        snprintf(scratch, sizeof(scratch), " - asking for an address, attempt %u",
                 dhcp_attempts());
        append_text(out, size, &used, scratch);
    }

    /* The clock, and NTP's part in it, as two separate claims */
    if (clock_is_running()) {
        const char *at = ntp_update_time(scratch, sizeof(scratch));

        if (at != NULL) {
            append_text(out, size, &used, ", clock running");
            append_temperature(out, size, &used, temperature);
            append_text(out, size, &used, ", Last NTP Update ");
            append_text(out, size, &used, at);
        } else {
            append_text(out, size, &used, ", clock running");
            append_temperature(out, size, &used, temperature);
            append_text(out, size, &used, ", set before this restart");
        }
    } else {
        append_temperature(out, size, &used, temperature);
    }
}

static void print_banner(void) {
    const uint8_t *mac = usb_ncm_get_mac_address(&net);
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));

    printf("\n");
    printf("ncm_http - USB Ethernet, Dynamic IP address from the host, "
           "Pico status page over HTTP\n");
    printf("=========================================="
           "===========================================\n");
    printf("build         %s (%s), built %s %s\n",
           BUILD_UF2_VERSION, BUILD_GIT_HASH, __DATE__, __TIME__);
    printf("lib_pico_usb, Pico SDK %s, lwIP %s, %s, USB on core %u\n",
           PICO_SDK_VERSION_STRING, LWIP_VERSION_STRING,
           CHIP_NAME, usb_device_get_irq_core());
    printf("board         %s\n", board_id);
    printf("MAC           %02X:%02X:%02X:%02X:%02X:%02X"
           " (from the board's unique id)\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf("IP            from DHCP; this build holds no address of its own\n");
    printf("HTTP          listening on port %u, %u connection slots,"
           " %u byte page buffer each\n",
           (unsigned) HTTP_PORT, (unsigned) HTTP_MAX_CONNECTIONS,
           (unsigned) HTTP_BODY_MAX);
#if SNTP_SERVER_DNS
    printf("NTP           from the lease (option 42) if it carries one, else %s\n",
           SNTP_SERVER_ADDRESS);
#else
    printf("NTP           from the lease (option 42) only;"
           " no fallback name compiled in\n");
#endif
    printf("aon           %s timer\n", AON_TIMER_NAME);
    console_describe();

    printf("last restart  %s\n",
           watchdog_caused_reboot() ? "watchdog or software reboot (warm)"
                                    : "power-on or reset button (cold)");
    clock_report();

    printf("\nThe host has to be sharing or bridging its network with this\n");
    printf("interface, or nothing will answer the address request. See\n");
    printf("docs/HOST_SETUP.md. Expect tens of seconds before an address\n");
    printf("appears: it is checked for duplicates before it is used.\n");
    printf("\nThen browse to the address this console prints, FROM THE HOST.\n");
    printf("With ICS or NAT nothing else on the network can reach it.\n");

#if LED_IS_RGB
    printf("\nLED status, from cold:\n");
    printf("     red flashing     no network link\n");
    printf("     blue flashing    link up, waiting for a DHCP address\n");
    printf("     green flashing   addressed, waiting for first NTP\n");
    printf("     green steady     NTP synchronised\n");
    printf("\n     Colour is the network stage, flashing or steady is the clock: any\n");
    printf("     colour goes steady once the clock is set, so red or blue steady\n");
    printf("     means the link or the address was lost after NTP had succeeded.\n");
#elif defined(PICO_DEFAULT_LED_PIN)
    printf("\nLED           flashing until the clock is set from NTP, then"
           " steady. Dark with\n");
    printf("              no link - a single LED cannot show the network\n");
    printf("              stage; the counters screen does.\n");
#endif

    printf("\nEsc then s for counters, t for the time.\n\n");
}

/* Windows loads a driver for the NCM function from a compatible ID it
 * fetches in two steps, and when it declines there is no way to tell from
 * the host side which step failed. These lines show what actually arrived. */
static void print_ms_os_counters(void) {
    usb_ms_os_stats_t ms_os;

    usb_ms_os_get_stats(&ms_os);

    printf("ms os desc            %s\n",
           ms_os.available ? "offered" : "NOT OFFERED - no compatible id");
    printf("  0xEE string         %lu requests, %lu stalled\n",
           (unsigned long) ms_os.signature_requests, (unsigned long) ms_os.signature_stalls);
    printf("  compatible id       %lu requests, %u bytes last sent\n",
           (unsigned long) ms_os.compat_id_requests, ms_os.compat_id_bytes_sent);

    if (!ms_os.properties_available) {
        printf("  friendly name       not offered\n");

        return;
    }

    printf("  friendly name       offered on interface %u\n", ms_os.properties_interface);
    printf("  properties          %lu requests, %u bytes last sent\n",
           (unsigned long) ms_os.properties_requests, ms_os.properties_bytes_sent);

    /* Zero requests here is the answer to "why has the name not changed":
     * Windows did not ask, which on a machine that has seen this vendor id,
     * product id and device version before means its osvc cache answered
     * for us. Bump DEVICE_VERSION and try again. A non-zero count with the
     * old name still showing means Windows asked, got the name, and chose
     * not to use it - which is a different problem and not one the device
     * can do anything about. */
    if (ms_os.properties_requests == 0) {
        printf("                      host has not asked - cached osvc? see DEVICE_VERSION\n");
    }
}

/* The whole lease on one line, with no leading label, so it reads the same
 * after "lease taken: " as it does in a column on the counters screen. */
static void print_lease(void) {
    const struct netif *netif = usb_ncm_lwip_netif();
    const ip_addr_t *dns = dns_getserver(0);

    print_ip(netif_ip4_addr(netif));
    printf("/%u gateway ", netmask_prefix(netif_ip4_netmask(netif)));
    print_ip(netif_ip4_gw(netif));
    printf(" dns ");

    if (dns != NULL && !ip_addr_isany(dns)) {
        print_ip(ip_2_ip4(dns));
    } else {
        printf("none in the lease");
    }

    printf("\n");
}

/* The HTTP server's own figures, which are the new part of this screen.
 *
 * Each line is here because it answers a question the page itself cannot:
 * a page that will not load is the case where the console is the only
 * instrument, and "three slots busy and two refused" or "forty write
 * retries" is the difference between a tuning problem and a fault. */
static void print_http_counters(void) {
    const http_stats_t *http = http_stats();

    printf("http port             %u, %u slots, %u busy now\n",
           (unsigned) HTTP_PORT, (unsigned) HTTP_MAX_CONNECTIONS, http_conn_in_use());
    printf("http listener         %s\n", listener != NULL ? "open" : "NOT OPEN - tcp_bind failed");
    printf("http connections      %lu accepted, %lu refused %s\n",
           (unsigned long) http->accepted, (unsigned long) http->refused,
           http->refused == 0 ? "ok" : "<-- raise HTTP_MAX_CONNECTIONS");
    printf("http requests         %lu, %lu pages, %lu not found, %lu not allowed, %lu rejected\n",
           (unsigned long) http->requests, (unsigned long) http->pages,
           (unsigned long) http->not_found, (unsigned long) http->not_allowed,
           (unsigned long) http->rejected_too_long);
    printf("http bytes out        %lu\n", (unsigned long) http->bytes_sent);
    printf("http page size        %u of %u bytes, %lu truncated %s\n",
           (unsigned) http->largest_page, (unsigned) HTTP_BODY_MAX,
           (unsigned long) http->truncated_pages,
           http->truncated_pages == 0 ? "ok" : "<-- raise HTTP_BODY_MAX");
    printf("http close abort      %lu %s\n", (unsigned long) http->close_aborted,
           http->close_aborted == 0 ? "ok" : "<-- tcp_close could not get memory");
    printf("http write retry      %lu (tcp_write returned ERR_MEM) %s\n",
           (unsigned long) http->write_retries,
           http->write_retries == 0 ? "ok" : "<-- raise MEM_SIZE or MEMP_NUM_TCP_SEG");
    printf("http closed early     %lu idle, %lu peer vanished\n",
           (unsigned long) http->idle_closed, (unsigned long) http->peer_gone);
}

/* Which NTP server is in use, and where it came from. The same reasoning
 * as the copy in examples/ncm_ntp: the banner states the policy, and
 * without this nothing said which one won, so a device that never got a
 * time looked the same whether the compiled-in fallback was blocked or the
 * lease pointed somewhere unreachable - and lwIP does not fall back from a
 * lease-supplied server. The provenance is exact: sntp_init() sets the
 * fallback by name, lwIP's DHCP path sets option 42 by address and clears
 * the name. */
static void print_ntp_server(void) {
    const ip_addr_t *addr = sntp_getserver(0);
    bool have_addr = addr != NULL && !ip_addr_isany(addr);

    printf("ntp server            ");

#if SNTP_SERVER_DNS
    {
        const char *name = sntp_getservername(0);

        if (name != NULL) {
            if (have_addr) {
                printf("%s, resolved to %s (compiled-in fallback)\n",
                       name, ipaddr_ntoa(addr));
            } else {
                printf("%s, not resolved yet (compiled-in fallback)\n", name);
            }

            return;
        }
    }
#endif

    if (have_addr) {
        printf("%s (from the lease, option 42)\n", ipaddr_ntoa(addr));
    } else {
        printf("none set yet\n");
    }
}

static void print_counters(void) {
    char scratch[40];

    printf("\n");
    printf("stage                 %s\n", stage_name());

    if (stage == STAGE_WAITING_LEASE) {
        printf("dhcp attempts         %u\n", dhcp_attempts());
    }

    printf("now                   %s\n", timestamp(scratch, sizeof(scratch)));
    printf("link                  %s\n", usb_ncm_lwip_link_up() ? "up" : "down");
    printf("dhcp restarts         %lu %s\n",
           (unsigned long) usb_ncm_lwip_dhcp_restarts(),
           usb_ncm_lwip_dhcp_restarts() == 0
               ? "(the first discover was answered)"
               : "(the host was slow to start serving, not a device fault)");
    printf("frames in / out       %lu / %lu\n",
           (unsigned long) usb_ncm_frames_received(&net),
           (unsigned long) usb_ncm_frames_sent(&net));
    printf("to stack              %lu, dropped %lu %s\n",
           (unsigned long) usb_ncm_lwip_frames_to_stack(),
           (unsigned long) usb_ncm_lwip_frames_dropped(),
           usb_ncm_lwip_frames_dropped() == 0 ? "ok" : "raise PBUF_POOL_SIZE");
    printf("ipv6 discarded        %lu (this build is IPv4 only)\n",
           (unsigned long) usb_ncm_lwip_frames_ipv6_discarded());
    printf("frames filtered       %lu (host filter 0x%02X)\n",
           (unsigned long) usb_ncm_frames_filtered(&net), usb_ncm_packet_filter(&net));
    printf("transmit refused      %lu %s\n",
           (unsigned long) usb_ncm_lwip_transmit_refused(),
           usb_ncm_lwip_transmit_refused() == 0 ? "ok" : "!!");
    printf("address               ");
    print_lease();
    printf("last frame in         ");

    if (seconds_since(counters.last_frame_ms) < 0) {
        printf("never\n");
    } else {
        printf("%lds ago\n", (long) seconds_since(counters.last_frame_ms));
    }

    printf("longest gap           %lus\n", (unsigned long) (counters.longest_gap_ms / 1000));
    printf("sntp                  %s, %lu updates, %lu skipped\n",
           sntp_running ? (sntp_enabled() ? "running" : "stopped") : "not started",
           (unsigned long) counters.time_updates, (unsigned long) counters.time_skipped);
    print_ntp_server();
    printf("last ntp update       ");

    {
        char at[48];

        if (ntp_update_time(at, sizeof(at)) == NULL) {
            printf("never on this run (the clock may predate it)\n");
        } else {
            printf("%s (%lds ago)\n", at,
                   (long) seconds_since(counters.last_update_ms));
        }
    }

    printf("clock                 ");
    clock_print();
    clock_report();

#if HTTP_TEMPERATURE
    {
        int tenths = temperature_tenths();

        printf("chip die temperature  %d.%dC (uncalibrated)\n",
               tenths / 10, tenths < 0 ? -(tenths % 10) : tenths % 10);
    }
#endif

    print_http_counters();
    console_print_counters();
    print_ms_os_counters();

#if LWIP_STATS && MEM_STATS
    printf("lwip heap             %u of %u bytes used, %u errors\n",
           (unsigned) lwip_stats.mem.max, (unsigned) MEM_SIZE,
           (unsigned) lwip_stats.mem.err);
#endif

    printf("bus resets            %lu\n", (unsigned long) usb_device_get_stats()->bus_resets);
    printf("\n");
}

/* Printed when it has changed, and once a minute regardless.
 *
 * The heartbeat matters as much as the change: a line that appeared only on
 * change would leave a settled board silent indefinitely, and silence from
 * a console cannot be told from a board that has stopped - which is the one
 * thing a status line exists to rule out. */
static void print_status(void) {
    static char previous[220];
    static uint32_t last_printed_ms;
    char current[220];
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    bool changed;
    bool heartbeat_due;

    /* Compared without the temperature, deliberately: the reading never
     * repeats, so every line would count as changed and print-on-change
     * would decay into printing every poll. The temperature is something
     * every line carries, not a reason to emit one. */
    compose_status(current, sizeof(current), NULL);

    changed = strcmp(current, previous) != 0;
    heartbeat_due = last_printed_ms == 0 ||
                    now_ms - last_printed_ms >= STATUS_HEARTBEAT_MS;

    if (!changed && !heartbeat_due) {
        return;
    }

    snprintf(previous, sizeof(previous), "%s", current);
    last_printed_ms = now_ms;

#if HTTP_TEMPERATURE
    {
        /* Composed again, now with the reading. Safe to reuse current:
         * the comparison copy is already in previous. */
        int tenths = temperature_tenths();
        char temperature[16];

        snprintf(temperature, sizeof(temperature), "%d.%d",
                 tenths / 10, tenths < 0 ? -(tenths % 10) : tenths % 10);
        compose_status(current, sizeof(current), temperature);
    }
#endif

    print_when();
    printf("%s\n", current);
}

/* The temperature goes on this line because the crystal's frequency
 * follows a cubic curve against it, so an adjustment without one cannot be
 * told apart from the room cooling. This example does not work out a rate -
 * examples/ncm_ntp is the one that characterises the clock - but a night of
 * these lines is still a usable record of correction against temperature. */
static void report_ntp_update(void) {
    ntp_update_pending = false;

    print_when();

#if HTTP_TEMPERATURE
    {
        int tenths = temperature_tenths();

        if (ntp_first_update) {
            printf("ntp reply accepted: clock set, first time this run"
                   " (%d.%dC)\n",
                   tenths / 10, tenths < 0 ? -(tenths % 10) : tenths % 10);
        } else {
            printf("ntp reply accepted: clock adjusted by %+lldms (%d.%dC)\n",
                   (long long) ntp_adjustment_ms,
                   tenths / 10, tenths < 0 ? -(tenths % 10) : tenths % 10);
        }
    }
#else
    if (ntp_first_update) {
        printf("ntp reply accepted: clock set, first time this run\n");
    } else {
        printf("ntp reply accepted: clock adjusted by %+lldms\n",
               (long long) ntp_adjustment_ms);
    }
#endif
}

/* Said once, the first time a browser actually asks for the page.
 *
 * Once rather than per request, for the reason compose_status() gives: a
 * page that reloads every five seconds would otherwise fill the log. But
 * the first one is worth a line, because "the host can reach the server" is
 * a different claim from "the device has an address", and until a request
 * arrives nothing on this console has demonstrated it. */
static void report_first_request(void) {
    print_when();
    printf("first http request served - the host can reach this device\n");
}

static void report_link_change(void) {
    link_reported = true;

    print_when();
    printf("link %s%s\n", link_up ? "up" : "down",
           link_up ? " - asking the host's network for an address" : "");
}

static void report_lease(void) {
    char scratch[24];

    lease_reported = true;

    print_when();
    printf("lease taken: ");
    print_lease();
    print_when();
    printf("serving http on http://%s",
           ip4addr_ntoa_r(netif_ip4_addr(usb_ncm_lwip_netif()), scratch, sizeof(scratch)));

    if (HTTP_PORT != 80) {
        printf(":%u", (unsigned) HTTP_PORT);
    }

    printf("/ - browse to it from the host\n");

    /* The name is the line worth reading, because it is the one that does
     * not change with the lease and does not have to be read off a console
     * at all. Printed second so that the address is still there when the
     * name is the thing that is not working. */
    if (mdns_url_name() != NULL) {
        print_when();
        printf("or by name on http://%s.local", mdns_url_name());

        if (HTTP_PORT != 80) {
            printf(":%u", (unsigned) HTTP_PORT);
        }

        printf("/ - no address needed\n");
    }
}

/* Esc then one key, as in the cdc_serial example. Any other key closes it. */
static void handle_console_input(void) {
    static bool menu_open;
    static uint32_t menu_opened_ms;
    int c = console_read_char();

    if (c < 0) {
        if (menu_open && to_ms_since_boot(get_absolute_time()) - menu_opened_ms > MENU_TIMEOUT_MS) {
            menu_open = false;
        }
        return;
    }

    if (!menu_open) {
        if (c == 0x1B) {
            menu_open = true;
            menu_opened_ms = to_ms_since_boot(get_absolute_time());
            printf("\n[s] counters  [t] time  [b] banner  [w] warm reboot\n");
        }
        return;
    }

    menu_open = false;

    switch (c) {
        case 's':
            print_counters();
            break;

        case 't':
            clock_print();
            break;

        case 'b':
            print_banner();
            break;

        /* A warm reset, which is the one restart the always-on timer is
         * expected to survive. The reset button pulls the RUN pin low and
         * that is a full system reset; this is the other kind, and having
         * it on a keypress is the only convenient way to tell the two
         * apart on a board with no debug probe attached. */
        case 'w':
            print_when();
            printf("rebooting (warm) - the clock should survive this\n");
            sleep_ms(50);           /* let the console drain */
            usb_device_reboot(false);   /* disconnects first, so the hub sees it go */
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */

static void on_device_configured(bool configured) {
    if (configured) {
        banner_pending = true;
    }
}

#ifndef USB_CONNECT_DELAY_MS
#define USB_CONNECT_DELAY_MS 0
#endif

/* The device is initialised with defer_connect, so the host sees nothing
 * until this runs. USB_CONNECT_DELAY_MS stands in for slow application
 * setup, such as mounting a flash file system, that should finish before
 * the host is told the device exists. 0 connects straight away. */
static void connect_when_ready(void) {
    if (USB_CONNECT_DELAY_MS > 0) {
        sleep_ms(USB_CONNECT_DELAY_MS);
    }

    usb_device_connect();
}

int main(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x2E8A,                /* Raspberry Pi; see the note below */
        .product_id = 0x0012,
        .device_version = DEVICE_VERSION,
        .manufacturer = "Serialcomms",
        .product = "Pico USB Ethernet (HTTP)",

        .max_power_ma = 250,
        .defer_connect = true,              /* see connect_when_ready() */
    };
    static const usb_ncm_config_t ncm_config = {
        .name = "USB Ethernet (NCM)",
    };
    static const usb_device_callbacks_t device_callbacks = {
        .configured = on_device_configured,
    };

    /* The hostname is what the device calls itself in its DHCP request, and
     * is what a router's client list and its DNS will show. Derived from
     * the board's unique id so that two of these on one network are
     * distinguishable, which a fixed name would not be.
     *
     * Worth more on this example than on ncm_ntp: a host whose DHCP server
     * registers names will let the page be reached as
     * http://pico-ncm-<id>/ rather than by remembering an address. Whether
     * it does is the host's business, not the device's. */
    static char hostname[sizeof("pico-ncm-") + 2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES];
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    usb_ncm_lwip_config_t lwip_config = {
        /* address, netmask and gateway are all unused in this build: the
         * lease decides them. The library ignores them in DHCP_CLIENT mode
         * and a zeroed struct is the honest way to say so. */
        .claim_frame = claim_frame,
        .link_changed = on_link_changed,
        .dhcp_bound = on_dhcp_bound,
    };

    uint32_t next_status_ms = 0;
    bool listener_open;

    led_init();
    temperature_init();

    pico_get_unique_board_id_string(board_id, sizeof(board_id));
    snprintf(hostname, sizeof(hostname), "pico-ncm-%s", board_id);
    lwip_config.hostname = hostname;

    /* OPTIONAL: a POSIX time zone, which makes localtime() and its
     * relatives give local time instead of UTC - on the page as well as on
     * the console. Left out deliberately: a board that reports somebody
     * else's time zone is worse than one that reports UTC and says so. For
     * Europe/London:
     *
     *   setenv("TZ", "GMT0BST,M3.5.0/1,M10.5.0/2", 1);
     *
     * The format is described at
     * https://ftp.gnu.org/old-gnu/Manuals/glibc-2.2.3/html_node/libc_431.html
     * and there is a table of them at
     * https://github.com/nayarsystems/posix_tz_db/blob/master/zones.csv */

    /* Class instances register themselves, so the order here is the order
     * of the interfaces in the configuration descriptor */
    console_register();
    usb_ncm_init(&net, &ncm_config);

    /* After usb_ncm_init() and before usb_device_init(). This installs the
     * NCM callbacks itself - frame_received stays NULL, because the receive
     * path has to be polled from one context - so usb_ncm_set_callbacks()
     * must not be called after it.
     *
     * It also initialises lwIP, which is why the listener is opened after
     * it and not before: tcp_new() on an uninitialised stack is not a
     * failure that reports itself. */
    usb_ncm_lwip_init(&net, &lwip_config);
    console_start();

    /* Needs the stack started and the interface added, so after the call
     * above. Before the listener rather than after only because the name is
     * the thing a user reaches the listener by. */
    mdns_begin();

    /* Opened once, now, rather than when an address arrives. The bind is to
     * IP4_ADDR_ANY, so a listener opened before the device has an address
     * is still the right listener afterwards, and opening it here means a
     * failure to open it is visible on the banner rather than forty seconds
     * later. */
    listener_open = listener_start();

    usb_device_set_callbacks(&device_callbacks);

#if USB_IRQ_CORE == 1
    usb_device_init_on_core1(&device_config);
#else
    usb_device_init(&device_config);
#endif

    connect_when_ready();

    while (true) {
        uint32_t now_ms = to_ms_since_boot(get_absolute_time());

        /* Frames in, then lwIP's timers - which is what runs DHCP, the
         * duplicate address check, DNS, SNTP and every TCP timer this
         * server depends on, including the poll callback that retries an
         * ERR_MEM write. Every tcp_* callback in this file is reached from
         * inside this one call, which is what makes NO_SYS=1 safe. */
        usb_ncm_lwip_poll();
        console_poll();

        dhcp_attempts_track();
        stage_track_lease_loss();
        led_update(now_ms);

        /* The console is for watching, and nothing on the network path
         * depends on it. Printing only while something is listening is
         * what stops a USB serial port with no reader from stalling the
         * network - and on this example a stalled main loop is a page that
         * half loads. */
        if (console_ready()) {
            if (console_new_session()) {
                banner_pending = true;
                next_status_ms = now_ms;    /* and where things stand, at once */
            }

            if (banner_pending) {
                banner_pending = false;
                print_banner();

                if (!listener_open) {
                    print_when();
                    printf("http listener did NOT open - port %u may be in use, "
                           "or lwIP is out of PCBs\n", (unsigned) HTTP_PORT);
                }
            }

            if (!link_reported) {
                report_link_change();
            }

            if (!lease_reported) {
                report_lease();
            }

            if (ntp_update_pending) {
                report_ntp_update();
            }

            if (first_request_reported && http_stats()->requests == 1) {
                /* Printed once: the condition stops being true as soon as
                 * a second request arrives, and the first one has by then
                 * been reported. */
                first_request_reported = false;
                report_first_request();
            }

            handle_console_input();

            if (now_ms >= next_status_ms) {
                next_status_ms = now_ms + STATUS_INTERVAL_MS;
                print_status();
            }
        }
    }
}

/*
 * A note on the vendor and product id above. 0x2E8A is Raspberry Pi's, and
 * the product ids in their range are theirs to assign: these examples use
 * one for convenience on a desk, not as something to ship. ncm_raw uses
 * 0x000E, ncm_ntp 0x0011 and this one 0x0012, so that a machine which has
 * seen one does not apply its cached answers to another. 0x0010 is left
 * unused.
 *
 * Several product ids in that range are already taken and must be avoided,
 * as listed in picotool's picoboot_connection.h:
 *
 *   0x0003  RP2040 BOOTSEL          0x0009  stdio USB
 *   0x0004  Picoprobe               0x000A  RP2040 stdio USB
 *   0x0005  MicroPython             0x000F  RP2350 BOOTSEL
 *
 * 0x000F is the RP2350's own BOOTSEL device; reusing it fails on Windows
 * with code 28 for exactly the caching reason described
 * at print_ms_os_counters() above. docs/HOST_WINDOWS.md has the recovery.
 */
