/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * ncm_iperf: throughput over the USB link. Takes a DHCP lease from the host,
 * listens for an iPerf test on TCP 5001, and runs one towards the host on a
 * keypress. ncm_http's network half with lwIP's lwiperf in place of the web
 * server.
 *
 * iPerf 2, NOT iperf3. lwiperf speaks the iPerf 2 protocol; an iperf3 client
 * never starts a test. Install "iperf" (apt, brew, or the Windows 2.x zip).
 *
 * CEILING. Full-speed bulk carries at most 19 x 64-byte transactions per 1 ms
 * frame: 9728 kbit/s before any framing. 6 to 9 Mbit/s is the link working.
 *
 * RUNNING IT. Host to device (the device always listens):
 *
 *   iperf -c <address on the console> -i 1 -t 30
 *
 * Device to host: run "iperf -s" on the host, then Esc then "c" here. The
 * target is the lease's gateway, which under ICS or NAT is the host. Test
 * from the host; another machine needs a port forward
 * (docs/HOST_SERVER_ACCESS.md). The host must be set up first
 * (docs/HOST_SETUP.md).
 *
 * lwIP SETTINGS. iperf_lwipopts.h overrides the library's TCP window, pools
 * and heap; the library default window caps throughput at about 4.4 Mbit/s
 * on the 5.35 ms round trip.
 *
 * MAIN LOOP. lwIP runs with NO_SYS=1, so every lwiperf callback runs inside
 * usb_ncm_lwip_poll(). The report callback only sets a flag; the loop prints
 * afterwards, keeping console output off the measured path. Only the USB
 * interrupt can move to core 1 (USB_IRQ_CORE=1); nothing in this file is
 * shared between cores.
 *
 * BUILD OPTIONS
 *
 *   -DIPERF_CONSOLE=usb|uart|none           console (usb default)
 *   -DIPERF_TCP_WND_SEGMENTS=8              TCP window, in MSS
 *   -DIPERF_PBUF_POOL_SIZE=16               receive buffers
 *   -DIPERF_MEM_SIZE=24576                  lwIP heap
 *   -DIPERF_CHECK_RX_DATA=1                 verify the test pattern
 *   -DPICO_USB_NCM_NTB_IN_SIZE=8192         NTB size, device to host
 *   -DPICO_USB_NCM_NTB_OUT_SIZE=4096        NTB size, host to device
 *   -DPICO_USB_RP2040_E15_FIX=0             E15 workaround off (RP2040)
 *   -DIPERF_PORT=5001                       listening port
 *   -DIPERF_TEMPERATURE=0                   leave out the chip sensor
 *   -DDEVICE_VERSION=0x0101                 see the note at the end
 *   -DUSB_IRQ_CORE=1                        USB interrupt on core 1
 *
 * RESULTS (Ubuntu, Tiny 2350):
 *
 *   inbound   6496 - 6576 kbit/s, 67%; only an undersized window moves it
 *   outbound  7712 kbit/s, 79%
 *
 *   TCP window           knee at 8 x MSS; 2 costs 33% inbound
 *   NCM transmit queue   2048 holds one frame and costs 5.7% outbound
 *   NTB size             +3.4% outbound at 8192, nothing inbound
 *   USB_IRQ_CORE=1       no change
 *   system clock         RP2040 125 -> 200 MHz: +3.8% in, +2.0% out
 *   chip                 RP2350 at 150 MHz beats RP2040 at 200 MHz by
 *                        11.3% outbound
 *   CDC console          costs about 11% inbound
 *
 * Both directions at once is not reachable through lwiperf's dual mode (see
 * iperf_client_start()). Datagrams per NTB, which might explain the inbound
 * ceiling, is not counted by the driver.
 */

/* Before the includes, because it decides whether one of them happens.
 * This example's CMakeLists.txt always passes it in with the same default,
 * so changing the value here alone has no effect on a CMake build; the
 * fallback is for building this file outside that CMakeLists. Declared up
 * here rather than down with the other options because an #if on it below
 * the includes would skip hardware/adc.h and then compile a body that
 * calls into it - which is an implicit-declaration warning and a link
 * error, not a quiet mistake, but a confusing one to read. */
#ifndef IPERF_TEMPERATURE
#define IPERF_TEMPERATURE       1
#endif

/* Where the console goes, and up here for the same reason as the option
 * above: it decides whether the CDC header is included at all.
 *
 * This exists because the console is not free. The CDC function adds two
 * endpoints to the bus, and while a terminal is attached the host polls the
 * bulk IN endpoint continuously; every poll that returns NAK still spends
 * one of the nineteen transaction slots in a frame, and those are the same
 * slots the network function is competing for. Measuring the link with an
 * instrument that consumes part of what is being measured is the problem
 * this option exists to quantify.
 *
 *   USB   the CDC console, which is what the other examples do
 *   UART  stdio on the board's default UART, which keeps every print and
 *         the menu but takes the CDC function off the bus entirely
 *   NONE  no console at all, so nothing prints and nothing is polled
 *
 * NONE is the clean measurement and UART is the one to use while working,
 * because it still reports. The difference between the two separates the
 * bus cost of the console from the processor cost of printing. */
#define IPERF_CONSOLE_USB       0
#define IPERF_CONSOLE_UART      1
#define IPERF_CONSOLE_NONE      2

#ifndef IPERF_CONSOLE
#define IPERF_CONSOLE           IPERF_CONSOLE_USB
#endif

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "pico/version.h"
#include "hardware/clocks.h"

#if IPERF_TEMPERATURE
#include "hardware/adc.h"
#endif

#include "pico_usb/usb_device.h"
#include "pico_usb/usb_ncm.h"
#include "pico_usb/usb_ncm_lwip.h"
#include "pico_usb/usb_ms_os.h"

#if IPERF_CONSOLE == IPERF_CONSOLE_USB
#include "pico_usb/usb_cdc.h"
#endif

#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/ip4_addr.h"
#include "lwip/dhcp.h"
#include "lwip/stats.h"
#include "lwip/tcp.h"
#include "lwip/apps/lwiperf.h"

#include "build_version.h"  /* BUILD_GIT_HASH, generated at build time */

#if USB_IRQ_CORE == 1
#include "pico_usb/usb_multicore.h"
#endif

#if PICO_RP2350
#define CHIP_NAME       "RP2350"
#else
#define CHIP_NAME       "RP2040"
#endif

/* How often the status is examined, and how often it is printed when
 * nothing about it has changed. The line is composed every
 * STATUS_INTERVAL_MS and printed only when it differs from the last one,
 * with a heartbeat every STATUS_HEARTBEAT_MS so that an idle board still
 * says so. */
#define STATUS_INTERVAL_MS      5000
#define STATUS_HEARTBEAT_MS     60000
#define MENU_TIMEOUT_MS         10000

/* iPerf 2's default. Changing it means telling the host too, with -p. */
#ifndef IPERF_PORT
#define IPERF_PORT              LWIPERF_TCP_PORT_DEFAULT
#endif

/* How long a keypress-started test runs for, and there is deliberately no
 * option for it, because there is nothing to set.
 *
 * lwiperf hardcodes the duration of a client test. In lwiperf.c:
 *
 *     TODO: implement passing duration/amount of bytes to transfer
 *     settings.amount = htonl((u32_t)-1000);
 *
 * where a negative amount is a time in hundredths of a second, so -1000 is
 * ten seconds, and lwIP's own comment says the API cannot carry anything
 * else. An IPERF_CLIENT_SECONDS option here would have compiled, been
 * documented, and done nothing - so this constant exists only to print the
 * right figure in the banner and must track lwIP rather than lead it.
 *
 * The host-to-device direction is unaffected: that test is started by the
 * host, so the host's own -t applies and a longer run is simply
 * `iperf -c <address> -t 60`. For a longer run in the other direction, run
 * several, or press 'c' again - which is also the better experiment, since
 * the best of several runs is more informative than one long one. */
#define IPERF_CLIENT_SECONDS    10

/*
 * THE SYSTEM CLOCK IS A CMAKE SETTING, AND THIS FILE DELIBERATELY HAS NO
 * OPTION FOR IT
 *
 * Running the same build on both chips left a question only a clock change
 * can answer: the RP2350 beat the RP2040 by 13.5% outbound and 7.7%
 * inbound, which rules out a pure bus limit - a bus limit does not move
 * when only the chip changes - but swapping the chip varies the clock and
 * the core together and cannot say how much was which.
 *
 * The way to vary the clock is at configure time:
 *
 *   cmake -B build -DPICO_USE_FASTEST_SUPPORTED_CLOCK=1 ...
 *
 * On an RP2040 that selects 200 MHz against the 125 MHz default - a 60%
 * lever, and in specification: Raspberry Pi certified the RP2040 for
 * 200 MHz in SDK 2.1.1, up from 133, provided the regulator is at 1.15 V
 * or above. On an RP2350 the same option changes nothing, because 150 MHz
 * remains the fastest figure certified there. So the clean version of this
 * experiment belongs on an RP2040.
 *
 * It must be that CMake variable and not a define in this file, for two
 * reasons found by reading the SDK rather than by assuming:
 *
 *   The voltage. The raise to 1.15 V lives in runtime_init_clocks.c, under
 *   `#if SYS_CLK_VREG_VOLTAGE_AUTO_ADJUST && defined(SYS_CLK_VREG_VOLTAGE_MIN)`,
 *   and clocks.h sets both only inside
 *   `#if PICO_RP2040 && (SYS_CLK_HZ == 200 * MHZ) && ...` - a compile-time
 *   test, resolved before main() runs. A runtime set_sys_clock_khz() call
 *   has no vreg handling at all, so it would reach 200 MHz at the default
 *   1.10 V, which is the out-of-specification case this option exists to
 *   avoid. The same block carries the 200 MHz PLL settings.
 *
 *   The reach. hardware_clocks/CMakeLists.txt turns that CMake variable
 *   into an INTERFACE compile definition, so it reaches the SDK's own
 *   sources. A target_compile_definitions on this example alone would
 *   reach this file and not runtime_init_clocks.c, which is where the work
 *   happens. SYS_CLK_MHZ has no CMake handling at all and is not a
 *   substitute.
 *
 * USB is unaffected either way, which is what makes this a measurement of
 * the stack and not of the bus: clk_usb comes from PLL_USB, and the clock
 * setup never touches it - set_sys_clock_pll() even parks clk_sys on
 * PLL_USB while it reconfigures PLL_SYS, which only works because the
 * 48 MHz USB clock keeps running throughout. So the 9728 kbit/s ceiling
 * below is the same at every clock.
 *
 * The banner reports the achieved clock, so a log says what it ran at.
 */

/* The full-speed bulk ceiling, in kbit/s, derived at the top of this file:
 * 19 transactions of 64 bytes in each 1 ms frame is 1216 bytes/ms, which is
 * 9728 kbit/s of payload. Every percentage this example prints is against
 * this figure, and it is a property of USB rather than of this device. */
#define USB_FS_BULK_KBITPS      9728u

/* This example's CMakeLists.txt always passes DEVICE_VERSION in, with the
 * same default, so changing the value below alone has no effect on a CMake
 * build - set it there or on the command line instead. The fallback is here
 * only for building this file outside that CMakeLists. */
#ifndef DEVICE_VERSION
#define DEVICE_VERSION          0x0100
#endif

/* The suffix on the .uf2 this was built as, passed in by CMake. Printed in
 * the banner so that it says which file is actually on the board, which the
 * git hash alone does not: several .uf2 files can share a commit. */
#ifndef BUILD_UF2_VERSION
#define BUILD_UF2_VERSION       "(no version set)"
#endif

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

static usb_ncm_t net;

#if IPERF_CONSOLE == IPERF_CONSOLE_USB
static usb_cdc_t console;
#endif

/* What the device has achieved so far, which is what the LED shows and what
 * the status line says. It only ever moves forwards, except back to
 * STAGE_NO_LINK when the host takes the interface down and back to
 * STAGE_WAITING_LEASE if a lease is lost with the link still up. */
typedef enum {
    STAGE_NO_LINK = 0,      /* the host has not enabled the interface */
    STAGE_WAITING_LEASE,    /* asking for an address, or checking the one offered */
    STAGE_READY,            /* addressed, and listening for a test */
} stage_t;

static stage_t stage;
static volatile bool banner_pending;
static bool link_up;
static bool link_reported = true;
static bool lease_reported = true;

/* The lwiperf sessions. The server one is the listener and lives for the
 * whole run; the client one exists only while a keypress-started test is in
 * flight. Kept apart so that an abort cannot take the listener down with
 * it, which one shared pointer would allow. */
static void *server_session;
static void *client_session;

/* A test is in flight. Set when this device starts one and cleared by the
 * report; for a host-started test it is set on the first report that there
 * is nothing to set it from, so this tracks only what this device knows it
 * started. See led_update() for what that costs. */
static bool client_running;

/* One finished test, waiting for the main loop to print it.
 *
 * Not volatile, unlike banner_pending above, and the difference is worth
 * being explicit about because getting it the wrong way round either way
 * is a real bug. banner_pending is set from the USB device callback, which
 * runs in interrupt context, so the compiler must not keep it in a
 * register across the loop. This struct is written by the lwiperf report
 * callback, which is reached from inside usb_ncm_lwip_poll() on the main
 * loop - the same context that reads it - so there is nothing to defend
 * against, and marking it volatile would make every member volatile and
 * then every ip_addr_t taken from it a qualifier the lwIP calls below
 * would refuse. */
typedef struct {
    bool pending;
    enum lwiperf_report_type type;
    ip_addr_t remote;
    uint32_t bytes;
    uint32_t ms;
    uint32_t kbitps;
    uint32_t frames_carrying;   /* frames in the direction the payload went */
    uint32_t frames_acking;     /* frames the other way, which are the ACKs */
    uint32_t segments;          /* TCP segments carrying it, in the test's direction */
} result_t;

static result_t last_result;

/* The best figure seen in each direction, which is what a sweep is looking
 * for: a run whose middle was disturbed by something else on the host is
 * common, and the best of several runs is more informative than the last. */
static uint32_t best_in_kbitps;
static uint32_t best_out_kbitps;

static struct {
    uint32_t tests_in;              /* host to device, completed */
    uint32_t tests_out;             /* device to host, completed */
    uint32_t tests_aborted;
    uint32_t last_frame_ms;         /* 0 = nothing received yet */
    uint32_t link_up_ms;            /* when the host last brought it up */
    uint32_t dhcp_tries_earlier;    /* attempts before the current message */
    uint8_t dhcp_tries_now;         /* lwIP's count for the message in flight */
    uint32_t frames_in_at_mark;     /* frames received when the window opened */
    uint32_t frames_out_at_mark;    /* frames sent when it opened */
    uint32_t tcp_xmit_at_mark;      /* TCP segments sent when the window opened */
    uint32_t tcp_recv_at_mark;      /* TCP segments received when it opened */
} counters;

/* ------------------------------------------------------------------------- */
/* LED                                                                       */
/* ------------------------------------------------------------------------- */

/* The LED reports the stage as a colour and activity as blinking, which on
 * this example means:
 *
 *   red steady       no link - the host has not brought the interface up
 *   blue flashing    asking for an address
 *   green steady     addressed, listening, idle
 *   green flashing   this device is running a test
 *
 * On a board with one LED it is dark, blinking or solid.
 *
 * Note what the green flash does NOT cover: a test the *host* started.
 * lwiperf reports a session when it finishes and says nothing when it
 * begins, so a device-side light cannot know a host-to-device test is
 * running. Rather than have the LED imply idleness while the bus is
 * saturated, the status line reports the direction after the fact and the
 * light is honest about only knowing its own tests.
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

/* True when the light should blink rather than sit steady: either the
 * device is still working towards an address, or it is running a test. */
static bool led_is_busy(void) {
    return stage == STAGE_WAITING_LEASE || client_running;
}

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

static uint8_t led_stage_colour(stage_t s) {
    switch (s) {
        case STAGE_NO_LINK:        return LED_RED;
        case STAGE_WAITING_LEASE:  return LED_BLUE;
        case STAGE_READY:          return LED_GREEN;
        default:                   return 0;
    }
}

static void led_update(uint32_t now_ms) {
    bool on = !led_is_busy() || ((now_ms / LED_BLINK_MS) & 1) == 0;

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

/* Dark with no link, blinking while working or testing, solid when ready */
static void led_update(uint32_t now_ms) {
    if (stage == STAGE_NO_LINK) {
        led_write(false);
    } else if (led_is_busy()) {
        led_write(((now_ms / LED_BLINK_MS) & 1) == 0);
    } else {
        led_write(true);
    }
}

#endif /* LED_IS_RGB */

/* ------------------------------------------------------------------------- */
/* The chip temperature                                                      */
/* ------------------------------------------------------------------------- */

#if IPERF_TEMPERATURE

/*
 * Hundredths of a degree, as an integer, matching examples/ncm_ntp.
 *
 * Integer because printing a float pulls the compiler's floating point
 * formatting into the image for one reading. The datasheet conversion is
 *
 *   T = 27 - (V - 0.706) / 0.001721
 *
 * which in microvolts and hundredths of a degree is the expression below,
 * with the division done last so the rounding happens once.
 *
 * And a caveat, because the number looks more authoritative than it is:
 * this sensor is uncalibrated, the datasheets quote several degrees of
 * part-to-part variation, and it reads the die rather than the room. It is
 * here because a sustained throughput test is the one workload this library
 * has that could warm a board measurably, and a figure that climbs through
 * a long run is worth seeing.
 */
static int32_t temperature_centi_c(void) {
    uint16_t raw;
    int32_t microvolts;

    adc_select_input(ADC_TEMPERATURE_CHANNEL_NUM);
    raw = adc_read();

    /* 12 bits over 3.3 V.
     *
     * The uint64_t cast is not decoration and this function shipped once
     * without it, reporting 641 degrees on a board at room temperature. A
     * reading near 27 C is a raw value around 876, and 876 * 3300000 is
     * 2,890,800,000 - past INT32_MAX, so the product wrapped negative, the
     * microvolt figure came out around -342,814, and the formula below
     * turned that into 641.10 C quite correctly. The arithmetic was never
     * wrong; the type was. Widen before multiplying, not after.
     *
     * This is examples/ncm_ntp's version verbatim, which had it right from
     * the start. Reinventing it was the mistake. */
    microvolts = (int32_t) (((uint64_t) raw * 3300000u) / 4096u);

    /* T = 27 - (V - 0.706) / 0.001721, in hundredths to avoid floating
     * point: 2700 - (uV - 706000) * 100 / 1721 */
    return 2700 - ((microvolts - 706000) * 100) / 1721;
}

static void temperature_init(void) {
    adc_init();
    adc_set_temp_sensor_enabled(true);
}

static void format_centi_c(char *out, size_t size, int32_t centi_c) {
    int32_t magnitude = centi_c < 0 ? -centi_c : centi_c;

    snprintf(out, size, "%s%ld.%02ld", centi_c < 0 ? "-" : "",
             (long) (magnitude / 100), (long) (magnitude % 100));
}

#else

static void temperature_init(void) {
}

#endif /* IPERF_TEMPERATURE */

/* ------------------------------------------------------------------------- */
/* Console                                                                   */
/* ------------------------------------------------------------------------- */

/* Three functions, one per variant, so that the main loop reads the same
 * whichever console is built.
 *
 * console_ready() is the one that matters. Every print in this file sits
 * behind it, which is what stops a console nobody is reading from blocking
 * the main loop - and on this example the main loop is the measured path,
 * so a blocked print would be recorded as a slow link. The NONE variant
 * returns false forever, and the compiler keeps the formatting code but
 * nothing ever reaches it. */

#if IPERF_CONSOLE == IPERF_CONSOLE_USB

/* Called before usb_ncm_init(), because class instances register themselves
 * in call order and that order is the order of the interfaces in the
 * configuration descriptor. */
static void console_init(void) {
    static const usb_cdc_config_t cdc_config = {
        .name = "ncm_iperf console",
    };

    usb_cdc_init(&console, &cdc_config);
    usb_cdc_stdio_init(&console);
}

static bool console_ready(void) {
    return usb_cdc_connected(&console);
}

static int console_read_char(void) {
    return usb_cdc_read_char(&console);
}

static const char *console_name(void) {
    return "usb cdc (shares the bus with the link)";
}

#elif IPERF_CONSOLE == IPERF_CONSOLE_UART

static void console_init(void) {
    stdio_uart_init();
}

/* A UART has no notion of a reader attached, so this is the one variant
 * that prints into the void if nothing is listening. That costs processor
 * time rather than bus time, which is the distinction this option is here
 * to draw, so it is left as it is rather than hidden behind a timer. */
static bool console_ready(void) {
    return true;
}

static int console_read_char(void) {
    return getchar_timeout_us(0);
}

static const char *console_name(void) {
    return "uart (off the usb bus)";
}

#else /* IPERF_CONSOLE_NONE */

static void console_init(void) {
}

static bool console_ready(void) {
    return false;
}

static int console_read_char(void) {
    return PICO_ERROR_TIMEOUT;
}

static const char *console_name(void) {
    return "none";
}

#endif /* IPERF_CONSOLE */

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

/* Uptime rather than a wall clock. This example deliberately has no NTP
 * client - it is about rates, not times of day - so there is no wall clock
 * to print and an uptime is the honest alternative. Anything correlating
 * these lines with something on the host can use the host's own clock. */
static const char *uptime(char *out, size_t size) {
    uint32_t seconds = to_ms_since_boot(get_absolute_time()) / 1000;

    snprintf(out, size, "%lu:%02lu:%02lu",
             (unsigned long) (seconds / 3600),
             (unsigned long) ((seconds / 60) % 60),
             (unsigned long) (seconds % 60));

    return out;
}

static void print_when(void) {
    char when[24];

    printf("up %s  ", uptime(when, sizeof(when)));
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

/* Average payload bytes per Ethernet frame, over the frames that carried
 * the payload - which is one direction only, and getting that wrong is what
 * the first measured run caught.
 *
 * A host-to-device test of 24,379,416 bytes reported 973 bytes per frame
 * against an MSS of 1460, which reads as TCP sending short segments and
 * sent me looking for a Nagle or a write-size problem that was not there.
 * The payload had arrived in 16,703 frames, at 1459.6 bytes each - TCP had
 * filled every segment perfectly. The other 8,359 frames in the divisor
 * were this device's own ACKs going back the other way, and dividing
 * inbound payload by frames in both directions is simply the wrong sum.
 *
 * So the figure is now per carrying frame, and the ACK count is reported
 * beside it rather than hidden in it, because the ACK rate is worth seeing
 * on its own: one ACK per two data segments is delayed ACK working as it
 * should, and a ratio near 1:1 would mean it was not. */
static uint32_t bytes_per_carrying_frame(uint32_t bytes, uint32_t frames) {
    if (frames == 0) {
        return 0;
    }

    return (bytes + frames / 2u) / frames;
}

/* True when the frame count cannot be the whole story, because the payload
 * divided by it comes out above the MSS - which no single frame can carry.
 *
 * This is not hypothetical and the first transmit test showed it: 8,821,344
 * bytes over 6,039 frames is 1460.73 bytes per frame against an MSS of
 * 1460, and the payload needed at least 6,043 segments. The frame counter
 * is read when lwiperf reports, and lwiperf reports when the last byte is
 * handed to TCP rather than when the last frame has left the controller, so
 * a few frames of the test are always still in flight. Four frames in six
 * thousand is immaterial to the rate and fatal to the per-frame figure,
 * which is why the figure is annotated rather than printed as though it
 * were exact. */
static bool frame_count_is_short(uint32_t bytes, uint32_t frames) {
    return frames == 0 || bytes_per_carrying_frame(bytes, frames) > TCP_MSS;
}

/* A percentage of the full-speed bulk ceiling, worked out in integers and
 * rounded to nearest. The ceiling is a constant of USB, not a measurement,
 * so this says how much of the bus the whole path managed to use. */
static uint32_t percent_of_ceiling(uint32_t kbitps) {
    return (kbitps * 100u + USB_FS_BULK_KBITPS / 2u) / USB_FS_BULK_KBITPS;
}


/* ------------------------------------------------------------------------- */
/* The lease                                                                 */
/* ------------------------------------------------------------------------- */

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

/* One-based: the first request in flight is attempt 1, not attempt 0 */
static unsigned dhcp_attempts(void) {
    return counters.dhcp_tries_earlier + counters.dhcp_tries_now + 1u;
}

static void tests_abort_all(void);

/* A lease that went away while the link stayed up.
 *
 * The library reports a lease arriving but not one going away, on the
 * grounds that an address of 0.0.0.0 can mean the client is still working
 * and the filtering belongs to the application. This is that filtering.
 * Without it the stage stays READY and the status light stays steady green
 * with no address - the one state in which the lights could tell a lie.
 *
 * Normal renewal does not come through here: lwIP keeps the address across
 * a renew, so this fires only once the lease is genuinely gone. */
static void stage_track_lease_loss(void) {
#if PICO_USB_NCM_LWIP_IS_DHCP_CLIENT
    if (stage != STAGE_READY) {
        return;
    }

    if (!ip4_addr_isany_val(*netif_ip4_addr(usb_ncm_lwip_netif()))) {
        return;
    }

    stage = STAGE_WAITING_LEASE;
    lease_reported = false;
    tests_abort_all();
#endif
}

/* The host, as far as this device is concerned: the default gateway from
 * the lease. Under Internet Connection Sharing or NAT that is the machine
 * the board is plugged into, which is exactly what a device-to-host test
 * should aim at, and it needs no configuration anywhere.
 *
 * Returns NULL when there is no gateway to aim at, which is every state
 * except READY. A bridged host is the one case where the gateway is some
 * other machine on the network; a test then measures the path to that
 * machine, over the real network, which is a different experiment and worth
 * knowing one is running. */
static const ip_addr_t *host_address(void) {
    const ip4_addr_t *gateway = netif_ip4_gw(usb_ncm_lwip_netif());

    if (gateway == NULL || ip4_addr_isany_val(*gateway)) {
        return NULL;
    }

    return netif_ip_gw4(usb_ncm_lwip_netif());
}

/* ------------------------------------------------------------------------- */
/* iPerf                                                                     */
/* ------------------------------------------------------------------------- */

/* Opens the window a bytes-per-frame figure is measured over. Called when
 * this device starts a test, and after every report, so that the frames
 * counted against a test are as nearly as possible the test's own. */
static void mark_frames(void) {
    counters.frames_in_at_mark = usb_ncm_frames_received(&net);
    counters.frames_out_at_mark = usb_ncm_frames_sent(&net);

#if TCP_STATS
    counters.tcp_xmit_at_mark = lwip_stats.tcp.xmit;
    counters.tcp_recv_at_mark = lwip_stats.tcp.recv;
#endif
}

static uint32_t frames_in_since_mark(void) {
    return usb_ncm_frames_received(&net) - counters.frames_in_at_mark;
}

static uint32_t frames_out_since_mark(void) {
    return usb_ncm_frames_sent(&net) - counters.frames_out_at_mark;
}

/* TCP segments counted in the direction a finished test ran, since the mark.
 *
 * READ THE CAVEAT BELOW BEFORE TREATING THE EXCESS AS RETRANSMISSION. An
 * earlier version of this file did exactly that and reported a transmit
 * test as 99% resent while the host was receiving it cleanly.
 *
 * The roundabout route exists because the obvious field does not: struct
 * stats_proto has xmit, recv, drop, chkerr, lenerr, memerr, rterr,
 * proterr, opterr, err and cachehit, and *no* retransmission counter. lwIP
 * does not count them.
 *
 * What these fields do count, on the transmit side, is **every attempt**.
 * tcp_output_segment() increments tcp.xmit and only then calls
 * ip_output_if(), so a frame this driver refuses because its transmit
 * queue is full has already been counted. The excess is therefore refused
 * output, and two runs establish it beyond argument:
 *
 *   queue 2048: xmit 12,064, data segments 6,041, excess 6,023,
 *               transmit refused 6,126
 *   queue 8192: xmit  9,570, data segments 6,385, excess 3,185,
 *               transmit refused 3,181
 *
 * The excess matches the refusal count to within four, and halved in
 * lockstep when the queue was enlarged. An earlier version of this comment
 * attributed it to bare ACKs - plausible, since
 * tcp_output_control_segment_netif() increments the same field, and wrong:
 * ACK traffic would not have halved because the queue grew. Enlarging the
 * queue was what disproved it.
 *
 * On the receive side none of this bites: a host-to-device test measured
 * 16,882 against 16,918 frames in, near enough 1:1.
 *
 * So the minimum is still worth printing beside the total, because a real
 * retransmission storm would show here too. But the difference is NOT a
 * retransmission count and this example no longer renders it as a
 * percentage, which read as a verdict when it was an artifact. The figures
 * that actually establish a clean transfer are the host's own byte total
 * against this device's, and `dropped`/`tcp dropped`/`tcp errors` being
 * zero. */
static uint32_t segments_since_mark(enum lwiperf_report_type type) {
#if TCP_STATS
    if (type == LWIPERF_TCP_DONE_SERVER) {
        return lwip_stats.tcp.recv - counters.tcp_recv_at_mark;
    }

    return lwip_stats.tcp.xmit - counters.tcp_xmit_at_mark;
#else
    (void) type;
    return 0;
#endif
}

/* The fewest segments a clean transfer of this many bytes could have used */
static uint32_t segments_minimum(uint32_t bytes) {
    return (bytes + TCP_MSS - 1u) / TCP_MSS;
}

static bool report_is_abort(enum lwiperf_report_type type) {
    switch (type) {
        case LWIPERF_TCP_DONE_SERVER:
        case LWIPERF_TCP_DONE_CLIENT:
            return false;
        default:
            return true;
    }
}

/* Called by lwiperf when a session finishes, from the main loop inside
 * usb_ncm_lwip_poll().
 *
 * Nothing is printed here. A USB serial write takes microseconds and would
 * land inside the very transfer being measured on a back-to-back test, so
 * the result is stashed and the loop prints it. Keeping the measured path
 * free of the measurement's own reporting is the whole reason this is two
 * functions rather than one printf. */
static void on_iperf_report(void *arg, enum lwiperf_report_type report_type,
                            const ip_addr_t *local_addr, u16_t local_port,
                            const ip_addr_t *remote_addr, u16_t remote_port,
                            u32_t bytes_transferred, u32_t ms_duration,
                            u32_t bandwidth_kbitpsec) {
    (void) arg;
    (void) local_addr;
    (void) local_port;
    (void) remote_port;

    last_result.type = report_type;
    last_result.bytes = bytes_transferred;
    last_result.ms = ms_duration;
    last_result.kbitps = bandwidth_kbitpsec;
    /* Which direction carried the payload decides which frame count is the
     * divisor and which is the ACKs: a server report means the host sent
     * and this device received. */
    if (report_type == LWIPERF_TCP_DONE_SERVER) {
        last_result.frames_carrying = frames_in_since_mark();
        last_result.frames_acking = frames_out_since_mark();
    } else {
        last_result.frames_carrying = frames_out_since_mark();
        last_result.frames_acking = frames_in_since_mark();
    }

    last_result.segments = segments_since_mark(report_type);

    if (remote_addr != NULL) {
        last_result.remote = *remote_addr;
    } else {
        ip_addr_set_zero(&last_result.remote);
    }

    if (report_is_abort(report_type)) {
        counters.tests_aborted++;
    } else if (report_type == LWIPERF_TCP_DONE_SERVER) {
        counters.tests_in++;

        if (bandwidth_kbitpsec > best_in_kbitps) {
            best_in_kbitps = bandwidth_kbitpsec;
        }
    } else {
        counters.tests_out++;

        if (bandwidth_kbitpsec > best_out_kbitps) {
            best_out_kbitps = bandwidth_kbitpsec;
        }
    }

    /* A client session is finished with as soon as it reports, and holding
     * the pointer afterwards would mean aborting freed memory. */
    if (report_type == LWIPERF_TCP_DONE_CLIENT || report_is_abort(report_type)) {
        client_session = NULL;
        client_running = false;
    }

    mark_frames();
    last_result.pending = true;
}

/* The listener, opened once at start-up rather than when an address
 * arrives. lwiperf binds to IP4_ADDR_ANY, so a listener opened before the
 * device has an address is still the right listener afterwards, and opening
 * it here means a failure to open is visible on the banner rather than when
 * a test is first attempted. */
static bool iperf_server_start(void) {
    if (IPERF_PORT == LWIPERF_TCP_PORT_DEFAULT) {
        server_session = lwiperf_start_tcp_server_default(on_iperf_report, NULL);
    } else {
        server_session = lwiperf_start_tcp_server(IP_ADDR_ANY, IPERF_PORT,
                                                  on_iperf_report, NULL);
    }

    return server_session != NULL;
}

/*
 * WHY THERE IS NO BOTH-DIRECTIONS OPTION, AT THE THIRD ATTEMPT
 *
 * lwiperf's dual and tradeoff modes cannot be used by this example at all,
 * and the attempt to make them work was worse than the original fault.
 *
 * Those modes start a server of their own, on a hardcoded port:
 *
 *     if (type != LWIPERF_CLIENT) {
 *       ret = lwiperf_start_tcp_server_impl(&state->conn_pcb->local_ip,
 *                                           LWIPERF_TCP_PORT_DEFAULT, ...);
 *       if (ret != ERR_OK) { lwiperf_abort(state); return NULL; }
 *
 * This example's own listener holds 5001 from start-up, so that bind always
 * failed and the test was always refused. The first version of this file
 * reported that as an lwIP heap problem, which it never was.
 *
 * The second version stood the listener down with lwiperf_abort() first.
 * That hung the board, because lwiperf_abort() does not close anything:
 *
 *     for (i = lwiperf_all_connections; i != NULL; ) {
 *       if ((i == lwiperf_session) || (i->related_master_state == ...)) {
 *         ...
 *         LWIPERF_FREE(lwiperf_state_tcp_t, dealloc);
 *
 * No tcp_close, no tcp_abort. It frees the state struct and leaves the
 * listening pcb bound to 5001 with its accept callback's argument pointing
 * at freed memory. So the port was still taken - the dual bind failed
 * anyway - and the next connection to arrive dereferenced a dangling
 * pointer. lwiperf offers no API that closes a listening server.
 *
 * So both directions at once is not reachable through dual mode, and this
 * example no longer pretends otherwise. It is reachable another way, with
 * two ordinary sessions that coexist happily:
 *
 *   on the host:      iperf -s &            then      iperf -c <pico ip>
 *   on this console:  ESC then 'c'          at the same time
 *
 * The inbound test uses this device's listener and the outbound one is a
 * plain LWIPERF_CLIENT, which binds no server, so neither needs port 5001
 * for anything the other is using. That measures the same thing dual mode
 * would have.
 */

/* Starts a test towards the host. One at a time: lwiperf's client state is
 * per-session and two at once would be measuring contention between them
 * rather than the link. Always LWIPERF_CLIENT - see the note above. */
static void iperf_client_start(const char *what) {
    const ip_addr_t *host = host_address();

    print_when();

    if (stage != STAGE_READY || host == NULL) {
        printf("no address yet - nothing to test against\n");
        return;
    }

    if (client_session != NULL) {
        printf("a test is already running - ESC then 'a' aborts it\n");
        return;
    }

    mark_frames();

    client_session = lwiperf_start_tcp_client(host, IPERF_PORT, LWIPERF_CLIENT,
                                              on_iperf_report, NULL);

    if (client_session == NULL) {
        /* For LWIPERF_CLIENT the only cause is the lwIP heap: no server is
         * bound in this mode, so the port cannot be in the way. The heap
         * has never been near its limit here, peaking at 2,340 bytes of
         * 10,240 during a test, so this should not happen. */
        printf("%s test would not start - the lwIP heap refused it\n", what);
        return;
    }

    client_running = true;

    printf("%s test started towards %s:%u - needs `iperf -s` on the host\n",
           what, ipaddr_ntoa(host), (unsigned) IPERF_PORT);
}

static void tests_abort_all(void) {
    if (client_session != NULL) {
        lwiperf_abort(client_session);
        client_session = NULL;
        client_running = false;
    }
}

/* ------------------------------------------------------------------------- */
/* The network                                                               */
/* ------------------------------------------------------------------------- */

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
        /* The lease goes with the link, and so does any test in flight. The
         * figures already measured do not: they are what this build
         * achieved and survive the interface being cycled. */
        stage = STAGE_NO_LINK;
        lease_reported = true;
        tests_abort_all();
    }
}

static void on_dhcp_bound(const struct netif *netif, void *context) {
    (void) netif;
    (void) context;

    lease_reported = false;
    stage = STAGE_READY;

    mark_frames();
}

static bool claim_frame(const uint8_t *frame, uint16_t len, void *context) {
    (void) frame;
    (void) len;
    (void) context;

    counters.last_frame_ms = to_ms_since_boot(get_absolute_time());

    /* No per-frame work beyond the timestamp, and deliberately so: this
     * callback is on the receive path of the thing being measured, and a
     * gap histogram or a byte count here would be measuring itself. The
     * NCM driver's own counters are free and are what the counters screen
     * reports.
     *
     * Nothing is claimed: everything this example cares about is IPv4 and
     * belongs to lwIP. */
    return false;
}

/* ------------------------------------------------------------------------- */
/* Console                                                                   */
/* ------------------------------------------------------------------------- */

static void print_ip(const ip4_addr_t *address) {
    printf("%u.%u.%u.%u",
           (unsigned) ip4_addr1(address), (unsigned) ip4_addr2(address),
           (unsigned) ip4_addr3(address), (unsigned) ip4_addr4(address));
}

static const char *stage_name(void) {
    switch (stage) {
        case STAGE_NO_LINK:       return "waiting for the host to bring the interface up";
        case STAGE_WAITING_LEASE: return "asking for an address";
        case STAGE_READY:         return "addressed, listening for a test";
        default:                  return "?";
    }
}

static const char *direction_name(enum lwiperf_report_type type) {
    switch (type) {
        case LWIPERF_TCP_DONE_SERVER:               return "host to device";
        case LWIPERF_TCP_DONE_CLIENT:               return "device to host";
        case LWIPERF_TCP_ABORTED_LOCAL:             return "aborted here";
        case LWIPERF_TCP_ABORTED_LOCAL_DATAERROR:   return "aborted here, bad data";
        case LWIPERF_TCP_ABORTED_LOCAL_TXERROR:     return "aborted here, transmit error";
        case LWIPERF_TCP_ABORTED_REMOTE:            return "aborted by the host";
        default:                                    return "?";
    }
}

/* Appends to a buffer, keeping the offset and never running off the end */
static void append_text(char *out, size_t size, size_t *used, const char *text) {
    while (*text != '\0' && *used + 1 < size) {
        out[(*used)++] = *text++;
    }

    out[*used] = '\0';
}

/* ", board temp 31.35C", or nothing when there is no reading to show */
static void append_temperature(char *out, size_t size, size_t *used,
                               const char *temperature) {
    if (temperature == NULL) {
        return;
    }

    append_text(out, size, used, ", board temp ");
    append_text(out, size, used, temperature);
    append_text(out, size, used, "C");
}

/* The status line, composed rather than printed, so that it can be compared
 * with the one before it and printed only when it has changed.
 *
 * What is deliberately NOT on it: anything that moves during a test. A line
 * carrying a byte count or a frame count would differ every time it was
 * composed and the only-on-change rule would decay into printing every five
 * seconds for as long as traffic flowed - during a test, which is when the
 * console should be quiet. The result is printed once, when it arrives. */
static void compose_status(char *out, size_t size, const char *temperature) {
    char scratch[64];
    size_t used = 0;

    out[0] = '\0';

    append_text(out, size, &used, "Pico IP ");

    if (stage == STAGE_READY) {
        append_text(out, size, &used,
                    ip4addr_ntoa_r(netif_ip4_addr(usb_ncm_lwip_netif()),
                                   scratch, sizeof(scratch)));
        snprintf(scratch, sizeof(scratch), ", listening on %u",
                 (unsigned) IPERF_PORT);
        append_text(out, size, &used, scratch);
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

    if (client_running) {
        append_text(out, size, &used, ", test running");
    }

    append_temperature(out, size, &used, temperature);

    if (stage == STAGE_READY && !client_running) {
        if (counters.tests_in == 0 && counters.tests_out == 0) {
            append_text(out, size, &used, ", no test run yet");
        } else {
            snprintf(scratch, sizeof(scratch), ", best %lu / %lu kbit/s in / out",
                     (unsigned long) best_in_kbitps, (unsigned long) best_out_kbitps);
            append_text(out, size, &used, scratch);
        }
    }
}

static void print_banner(void) {
    const uint8_t *mac = usb_ncm_get_mac_address(&net);
    char board_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

    pico_get_unique_board_id_string(board_id, sizeof(board_id));

    printf("\n");
    printf("ncm_iperf - USB Ethernet, Dynamic IP address from the host, "
           "throughput measured with iPerf\n");
    printf("==========================================="
           "=============================================\n");
    printf("build         %s (%s), built %s %s\n",
           BUILD_UF2_VERSION, BUILD_GIT_HASH, __DATE__, __TIME__);
    /* The achieved clock, read from the hardware rather than from
     * SYS_CLK_HZ, so a sweep's logs say what each build actually ran at
     * and a clock that did not take is visible. See the note on
     * PICO_USE_FASTEST_SUPPORTED_CLOCK at the top of this file. */
    printf("lib_pico_usb, Pico SDK %s, lwIP %s, %s at %lu MHz, USB on core %u\n",
           PICO_SDK_VERSION_STRING, LWIP_VERSION_STRING, CHIP_NAME,
           (unsigned long) (clock_get_hz(clk_sys) / 1000000u),
           usb_device_get_irq_core());
    printf("board         %s\n", board_id);
    printf("MAC           %02X:%02X:%02X:%02X:%02X:%02X (from the board's unique id)\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf("IP            from DHCP; this build holds no address of its own\n");
    printf("protocol      iPerf 2 on port %u - iperf3 will NOT work, see main.c\n",
           (unsigned) IPERF_PORT);
    printf("bus ceiling   %u kbit/s payload (full-speed bulk, 19 x 64 bytes per 1ms frame)\n",
           (unsigned) USB_FS_BULK_KBITPS);
    printf("tcp window    %u bytes (%u x MSS), send buffer %u bytes\n",
           (unsigned) TCP_WND, (unsigned) (TCP_WND / TCP_MSS),
           (unsigned) TCP_SND_BUF);
    printf("ntb sizes     %u in, %u out, up to %u datagrams per block\n",
           (unsigned) PICO_USB_NCM_NTB_IN_SIZE,
           (unsigned) PICO_USB_NCM_NTB_OUT_SIZE,
           (unsigned) PICO_USB_NCM_MAX_DATAGRAMS_OUT);
    printf("\n");
    printf("to measure    host to device:  iperf -c <the address above> -i 1 -t 30\n");
    printf("              device to host:  iperf -s on the host, then ESC then 'c' here\n");
    printf("              a test started here runs for %us (fixed by lwIP)\n",
           (unsigned) IPERF_CLIENT_SECONDS);
    printf("              both at once:    `iperf -s &` then `iperf -c`, and 'c' here\n");
    printf("\n");
    printf("LED status    Red Steady     - no network\n");
    printf("              Blue Flashing  - waiting for DHCP address\n");
    printf("              Green Steady   - addressed and listening\n");
    printf("              Green Flashing - running a test started here\n");
    printf("\n");
    printf("ESC           for the menu\n");
    printf("\n");
}

static void print_lease(void) {
    struct netif *netif = usb_ncm_lwip_netif();

    if (ip4_addr_isany_val(*netif_ip4_addr(netif))) {
        printf("none yet\n");
        return;
    }

    print_ip(netif_ip4_addr(netif));
    printf(" via ");
    print_ip(netif_ip4_gw(netif));
    printf("\n");
}

/* One finished test, with the arithmetic that puts the figure in context.
 * Printed from the main loop, not from the report callback - see
 * on_iperf_report(). */
static void report_result(void) {
    result_t result;

    /* Copied out before printing: the console write below can take long
     * enough for another report to arrive behind it, and a line assembled
     * from two tests would be worse than a line that is late. */
    result = last_result;
    last_result.pending = false;

    print_when();

    if (report_is_abort(result.type)) {
        printf("test %s after %lu bytes in %lums\n", direction_name(result.type),
               (unsigned long) result.bytes, (unsigned long) result.ms);
        return;
    }

    printf("test %s: %lu kbit/s (%lu%% of the %u kbit/s bus ceiling)\n",
           direction_name(result.type), (unsigned long) result.kbitps,
           (unsigned long) percent_of_ceiling(result.kbitps),
           (unsigned) USB_FS_BULK_KBITPS);

    print_when();
    printf("              %lu bytes in %lums, %lu frames at %lu bytes each",
           (unsigned long) result.bytes, (unsigned long) result.ms,
           (unsigned long) result.frames_carrying,
           (unsigned long) bytes_per_carrying_frame(result.bytes,
                                                    result.frames_carrying));

    /* Said plainly rather than printed as a figure to be believed - see
     * frame_count_is_short(). A per-frame figure at or just under the MSS
     * is TCP filling its segments, which is what a bulk transfer should
     * do; one above the MSS means the count was taken mid-flight. */
    if (frame_count_is_short(result.bytes, result.frames_carrying)) {
        printf(" (frames still draining; >= MSS)\n");
    } else {
        printf("\n");
    }

    /* The ACKs, counted separately - see bytes_per_carrying_frame(). They
     * are real work on the other bulk endpoint and the ratio says whether
     * delayed ACK is doing its job. */
    print_when();
    printf("              %lu ack frames back", (unsigned long) result.frames_acking);

    if (result.frames_acking > 0) {
        printf(", 1 per %lu.%lu data frames\n",
               (unsigned long) (result.frames_carrying / result.frames_acking),
               (unsigned long) ((result.frames_carrying * 10u / result.frames_acking) % 10u));
    } else {
        printf("\n");
    }

#if TCP_STATS
    /* Segments against the minimum a clean transfer needs - see
     * segments_since_mark() for why this stands in for a retransmission
     * count. Excess work here with a disappointing figure points at the
     * buffer pools in iperf_lwipopts.h rather than at the bus. */
    {
        uint32_t minimum = segments_minimum(result.bytes);

        print_when();
        printf("              %lu tcp segments against %lu data segments minimum",
               (unsigned long) result.segments, (unsigned long) minimum);

        /* No percentage, and no verdict. On a transmit test the total
         * includes every attempt the transmit queue refused, so it runs
         * above the data segments by roughly the refusal count with
         * nothing wrong - see segments_since_mark(). `transmit refused` on
         * the counters screen is the figure that explains the difference,
         * and `tcp dropped` and `tcp errors` are what would show real
         * trouble. */
        if (result.type == LWIPERF_TCP_DONE_CLIENT) {
            printf(" (+ refused attempts)\n");
        } else {
            printf("\n");
        }
    }

    if (usb_ncm_lwip_frames_dropped() != 0) {
        print_when();
        printf("              %lu frames dropped into the stack"
               " <-- raise IPERF_PBUF_POOL_SIZE\n",
               (unsigned long) usb_ncm_lwip_frames_dropped());
    }
#endif
}

static void print_iperf_counters(void) {
    printf("iperf port            %u (iPerf 2 protocol, not iperf3)\n",
           (unsigned) IPERF_PORT);
    printf("iperf listener        %s\n",
           server_session != NULL ? "open" : "NOT OPEN - port in use, or lwIP out of PCBs");
    printf("iperf tests           %lu in, %lu out, %lu aborted\n",
           (unsigned long) counters.tests_in, (unsigned long) counters.tests_out,
           (unsigned long) counters.tests_aborted);
    printf("iperf best in         ");

    if (best_in_kbitps == 0) {
        printf("none yet (run `iperf -c` on the host)\n");
    } else {
        printf("%lu kbit/s (%lu%% of the bus ceiling)\n",
               (unsigned long) best_in_kbitps,
               (unsigned long) percent_of_ceiling(best_in_kbitps));
    }

    printf("iperf best out        ");

    if (best_out_kbitps == 0) {
        printf("none yet (ESC then 'c', with `iperf -s` on the host)\n");
    } else {
        printf("%lu kbit/s (%lu%% of the bus ceiling)\n",
               (unsigned long) best_out_kbitps,
               (unsigned long) percent_of_ceiling(best_out_kbitps));
    }

    printf("iperf running         %s\n", client_running ? "yes, started here" : "no");
}

/* The settings that decide the figure, printed beside it so that a console
 * log is self-describing. A sweep produces several of these logs and
 * nothing else in them says which build they came from.
 *
 * Everything here is read from the macro lwIP ended up with rather than
 * from the IPERF_* option that was meant to set it - TCP_WND / TCP_MSS for
 * the segment count, not IPERF_TCP_WND_SEGMENTS. The two should agree, and
 * printing the effective value is what would show it if they ever did not.
 * It also means this file does not depend on the options header having
 * been reached, which the syntax checker exercises. */
static void print_tuning(void) {
    printf("tcp window            %u bytes (%u x MSS of %u)\n",
           (unsigned) TCP_WND, (unsigned) (TCP_WND / TCP_MSS), (unsigned) TCP_MSS);
    printf("tcp send buffer       %u bytes, %u segments queued\n",
           (unsigned) TCP_SND_BUF, (unsigned) TCP_SND_QUEUELEN);
    /* "segment buffers", not "segments": the counters screen also reports
     * lwIP's segment *totals* from TCP_STATS, and the first measured run
     * printed both under the same "tcp segments" label - one saying 32 and
     * the other 8352 out, 16704 in. Two different quantities cannot share a
     * label on a screen whose whole purpose is being read quickly. */
    printf("tcp segment buffers   %u\n", (unsigned) MEMP_NUM_TCP_SEG);
    printf("pbuf pool             %u buffers of %u bytes (%u bytes)\n",
           (unsigned) PBUF_POOL_SIZE, (unsigned) PBUF_POOL_BUFSIZE,
           (unsigned) (PBUF_POOL_SIZE * PBUF_POOL_BUFSIZE));
    printf("ntb in / out          %u / %u bytes, %u datagrams max\n",
           (unsigned) PICO_USB_NCM_NTB_IN_SIZE,
           (unsigned) PICO_USB_NCM_NTB_OUT_SIZE,
           (unsigned) PICO_USB_NCM_MAX_DATAGRAMS_OUT);

    /* The queue the transmit path actually has, in frames rather than
     * bytes, because frames is the figure that decides whether the driver
     * can aggregate at all. One frame is the library default and means it
     * cannot: see the note in this example's CMakeLists.txt. */
    printf("ncm tx queue          %u bytes, holds %u frames of %u\n",
           (unsigned) PICO_USB_NCM_TX_QUEUE_SIZE,
           (unsigned) (PICO_USB_NCM_TX_QUEUE_SIZE / (PICO_USB_NCM_MTU + 2)),
           (unsigned) PICO_USB_NCM_MTU);

    /* Last, and on every screen, because a result pasted into a log is not
     * interpretable without it: the USB console shares the bus with the
     * link being measured and the other two do not. */
    printf("console               %s\n", console_name());
}

static void print_counters(void) {
    char scratch[40];

    printf("\n");
    printf("stage                 %s\n", stage_name());

    if (stage == STAGE_WAITING_LEASE) {
        printf("dhcp attempts         %u\n", dhcp_attempts());
    }

    printf("uptime                %s\n", uptime(scratch, sizeof(scratch)));
    printf("link                  %s", usb_ncm_lwip_link_up() ? "up" : "down");

    /* How long the link has been up, which is the figure that says whether
     * a test ran on a settled interface or one the host had just brought
     * up - a host still enumerating is slower than one that has finished,
     * and a measurement taken in the first few seconds will say so. */
    if (seconds_since(counters.link_up_ms) < 0) {
        printf("\n");
    } else {
        printf(" for %lds\n", (long) seconds_since(counters.link_up_ms));
    }

    printf("address               ");
    print_lease();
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
           usb_ncm_lwip_frames_dropped() == 0 ? "ok" : "<-- raise IPERF_PBUF_POOL_SIZE");
    printf("ipv6 discarded        %lu (this build is IPv4 only)\n",
           (unsigned long) usb_ncm_lwip_frames_ipv6_discarded());
    printf("frames filtered       %lu (host filter 0x%02X)\n",
           (unsigned long) usb_ncm_frames_filtered(&net), usb_ncm_packet_filter(&net));
    /* Worth little, as it turns out, and this label has now been wrong in
     * both directions. "Expected under load" let a 99.9% refusal rate pass
     * as normal; the replacement pointed at the queue as though the
     * refusals were the cost. Measuring both ways settled it: a build with
     * zero refusals ran 184 kbit/s SLOWER than one with six, because the
     * second had a larger NTB. Eliminating refusals entirely is worth about
     * 1%; the block size is worth three times that on its own.
     *
     * So this counts flow control working - lwIP offered a frame, the queue
     * was full, it will offer again on the next poll - and a high rate is
     * worth noticing rather than fixing. The counter that did cost real
     * throughput is `tcp write deferred`. */
    printf("transmit refused      %lu %s\n",
           (unsigned long) usb_ncm_lwip_transmit_refused(),
           usb_ncm_lwip_transmit_refused() == 0
               ? "ok"
               : "(queue was full when lwIP offered; costs ~1% at most)");
    printf("blocks rejected       %lu %s\n",
           (unsigned long) usb_ncm_blocks_rejected(&net),
           usb_ncm_blocks_rejected(&net) == 0 ? "ok" : "<-- host sent a malformed NTB");
    printf("last frame in         ");

    if (seconds_since(counters.last_frame_ms) < 0) {
        printf("never\n");
    } else {
        printf("%lds ago\n", (long) seconds_since(counters.last_frame_ms));
    }

    print_iperf_counters();
    print_tuning();

#if TCP_STATS
    /* lwIP counts no retransmissions - see segments_since_mark() - so these
     * are segment totals and the error counters, which is what it does
     * offer. The per-test line compares segments against the minimum. */
    printf("tcp segments          %lu out, %lu in\n",
           (unsigned long) lwip_stats.tcp.xmit, (unsigned long) lwip_stats.tcp.recv);
    printf("tcp dropped           %lu %s\n", (unsigned long) lwip_stats.tcp.drop,
           lwip_stats.tcp.drop == 0 ? "ok" : "(arrived outside the window, or for no pcb)");
    /* Not a memory shortage, despite the name, and the first transmit test
     * proved it: 12,242 of these with the lwIP heap at 2,420 of 10,240
     * bytes. lwIP increments tcp.memerr in tcp_write() when snd_queuelen
     * has reached TCP_SND_QUEUELEN, which is how a sender going flat out is
     * told to wait - so on a transmit test it counts back-pressure
     * arriving, not memory running out. The earlier hint here said to raise
     * IPERF_MEM_SIZE, which would have had no effect whatever. */
    printf("tcp write deferred    %lu %s\n", (unsigned long) lwip_stats.tcp.memerr,
           lwip_stats.tcp.memerr == 0
               ? "ok"
               : "(send queue full; flow control, not a memory shortage)");
    printf("tcp errors            %lu %s\n", (unsigned long) lwip_stats.tcp.err,
           lwip_stats.tcp.err == 0 ? "ok" : "(connections reset or refused)");
#endif

#if LWIP_STATS && MEM_STATS
    printf("lwip heap             %u of %u bytes used, %u errors\n",
           (unsigned) lwip_stats.mem.max, (unsigned) MEM_SIZE,
           (unsigned) lwip_stats.mem.err);
#endif

#if IPERF_TEMPERATURE
    format_centi_c(scratch, sizeof(scratch), temperature_centi_c());
    printf("chip die temperature  %sC (uncalibrated)\n", scratch);
#endif

    printf("bus resets            %lu\n", (unsigned long) usb_device_get_stats()->bus_resets);
#if PICO_USB_RP2040_E15_FIX
    printf("e15 deferrals         %lu\n", (unsigned long) usb_device_get_stats()->e15_deferrals);
#else
    printf("e15 deferrals         workaround off\n");
#endif
    printf("\n");
}

/* Printed when it has changed, and once a minute regardless.
 *
 * The heartbeat matters as much as the change: a line that appeared only on
 * change would leave an idle board silent indefinitely, and silence from a
 * console cannot be told from a board that has stopped. */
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

#if IPERF_TEMPERATURE
    {
        /* Composed again, now with the reading. Safe to reuse current: the
         * comparison copy is already in previous. */
        char temperature[16];

        format_centi_c(temperature, sizeof(temperature), temperature_centi_c());
        compose_status(current, sizeof(current), temperature);
    }
#endif

    print_when();
    printf("%s\n", current);
}

static void report_link_change(void) {
    link_reported = true;

    print_when();

    if (link_up) {
        printf("host brought the interface up - asking for an address\n");
    } else {
        printf("host took the interface down - any test in flight was abandoned\n");
    }
}

static void report_lease(void) {
    lease_reported = true;

    print_when();

    if (stage == STAGE_READY) {
        printf("address ");
        print_lease();
        print_when();
        printf("listening on %u - `iperf -c ", (unsigned) IPERF_PORT);
        print_ip(netif_ip4_addr(usb_ncm_lwip_netif()));
        printf(" -i 1 -t 30` from the host\n");
    } else {
        printf("lease lost while the link stayed up - asking again\n");
    }
}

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
            printf("\n[s] counters  [b] banner  [c] test to host  [d] both ways? "
                   "[a] abort  [w] warm reboot\n");
        }
        return;
    }

    menu_open = false;

    switch (c) {
        case 's':
            print_counters();
            break;

        case 'b':
            print_banner();
            break;

        /* One direction, device to host. The plain case and the one to
         * measure first: the transmit path is this library's own code,
         * where the receive path is shared with whatever the host's NCM
         * driver chooses to send. */
        case 'c':
            iperf_client_start("device to host");
            break;

        /* 'd' was both directions at once and is gone: lwiperf's dual mode
         * cannot work here and the attempt to make it work hung the board.
         * The note above iperf_client_start() has the detail and the way to
         * measure both directions without it, which this prints. */
        case 'd':
            print_when();
            printf("both directions needs two sessions - lwiperf's dual mode\n");
            print_when();
            printf("              cannot run here. On the host: `iperf -s &` then\n");
            print_when();
            printf("              `iperf -c %s`, and press 'c' here while it runs\n",
                   ipaddr_ntoa(netif_ip_addr4(usb_ncm_lwip_netif())));
            break;

        case 'a':
            print_when();

            if (client_session == NULL) {
                printf("no test started here is running\n");
            } else {
                printf("aborting the test started here\n");
                tests_abort_all();
            }
            break;

        /* A warm reset, which is the one restart that is not a power
         * cycle. Useful here for starting a sweep's next run without
         * unplugging the board, which would also reset the host's idea of
         * the interface. */
        case 'w':
            print_when();
            printf("rebooting (warm)\n");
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

int main(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x2E8A,                /* Raspberry Pi; see the note below */
        .product_id = 0x0013,
        .device_version = DEVICE_VERSION,
        .manufacturer = "Serialcomms",
        .product = "Pico USB Ethernet (iPerf)",

        .max_power_ma = 250,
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
     * distinguishable, which a fixed name would not be. */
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

    /* Class instances register themselves, so the order here is the order
     * of the interfaces in the configuration descriptor. On the UART and
     * NONE builds console_init() registers nothing, and the NCM function
     * is the only one on the bus. */
    console_init();
    usb_ncm_init(&net, &ncm_config);

    /* After usb_ncm_init() and before usb_device_init(). This installs the
     * NCM callbacks itself - frame_received stays NULL, because the receive
     * path has to be polled from one context - so usb_ncm_set_callbacks()
     * must not be called after it.
     *
     * It also initialises lwIP, which is why the listener is opened after
     * it and not before: lwiperf on an uninitialised stack is not a failure
     * that reports itself. */
    usb_ncm_lwip_init(&net, &lwip_config);

    listener_open = iperf_server_start();

    usb_device_set_callbacks(&device_callbacks);

#if USB_IRQ_CORE == 1
    usb_device_init_on_core1(&device_config);
#else
    usb_device_init(&device_config);
#endif

    while (true) {
        uint32_t now_ms = to_ms_since_boot(get_absolute_time());

        /* Frames in, then lwIP's timers - which is what runs DHCP, the
         * duplicate address check and every TCP timer a test depends on,
         * including the retransmission that a dropped frame turns into.
         * Every lwiperf callback in this file is reached from inside this
         * one call, which is what makes NO_SYS=1 safe.
         *
         * On this example it is also the measured path. Anything added to
         * this loop is added to every test's result. */
        usb_ncm_lwip_poll();

        dhcp_attempts_track();
        stage_track_lease_loss();
        led_update(now_ms);

        /* The console is for watching, and nothing on the network path
         * depends on it. Printing only while something is listening is
         * what stops a USB serial port with no reader from stalling the
         * network - which on this example would be measured as slowness. */
        if (console_ready()) {
            if (banner_pending) {
                banner_pending = false;
                print_banner();

                if (!listener_open) {
                    print_when();
                    printf("iperf listener did NOT open - port %u may be in use, "
                           "or lwIP is out of PCBs\n", (unsigned) IPERF_PORT);
                }
            }

            if (!link_reported) {
                report_link_change();
            }

            if (!lease_reported) {
                report_lease();
            }

            if (last_result.pending) {
                report_result();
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
 * 0x000E, ncm_ntp 0x0011, ncm_http 0x0012, this one 0x0013, ssh_server
 * 0x0014 and ssh_client 0x0017, so that a machine which has seen one does
 * not apply its cached answers to another. 0x0010 is hid_joystick's.
 *
 * Several product ids in that range are already taken and must be avoided,
 * as listed in picotool's picoboot_connection.h:
 *
 *   0x0003  RP2040 BOOTSEL          0x0009  stdio USB
 *   0x0004  Picoprobe               0x000A  RP2040 stdio USB
 *   0x0005  MicroPython             0x000F  RP2350 BOOTSEL
 *
 * docs/HOST_WINDOWS.md has the recovery for a host that has cached a failure
 * against one of these.
 */
