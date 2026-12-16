/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The SSH console server on a PC, for testing against real SSH clients.
 *
 * lwIP and the server sources are the ones the device builds; what is
 * replaced is underneath them: a Linux TAP interface stands in for the USB
 * NCM link, a file for the flash sector holding the host key, and the
 * host's getrandom() for the hardware entropy source. run.sh creates the
 * TAP interface and drives OpenSSH (and PuTTY's plink, if installed)
 * against this program.
 *
 *   harness TAP_NAME KEY_FILE [SECONDS]
 *
 * Address 192.168.77.2/24, user "pico", password "secret". The console
 * application prints a greeting on login and echoes each line back in
 * capitals, which is what run.sh checks for.
 */

#include "pico_usb/usb_ncm_sshd.h"
#include "sshd_internal.h"

#include "lwip/etharp.h"
#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#define FRAME_MAX   1600

static int tap_fd = -1;
static volatile sig_atomic_t stop_requested;
static const char *key_file;
static struct netif net;

/* ------------------------------------------------------------------------- */
/* Platform pieces the library expects                                       */
/* ------------------------------------------------------------------------- */

uint32_t sys_now(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t) (ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

bool usb_ncm_lwip_link_up(void) {
    return true;
}

bool usb_ncm_lwip_in_poll(void) {
    return false;
}

void usb_memory_barrier(void) {
}

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void) data;
    ssize_t got = getrandom(output, len, 0);

    *olen = got > 0 ? (size_t) got : 0;
    return got == (ssize_t) len ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* Key storage in a file                                                     */
/* ------------------------------------------------------------------------- */

const uint8_t *sshd_storage_read(void) {
    static uint8_t record[SSHD_STORAGE_SIZE];
    FILE *f = fopen(key_file, "rb");

    memset(record, 0xFF, sizeof record);    /* an erased sector */
    if (f != NULL) {
        size_t got = fread(record, 1, sizeof record, f);
        (void) got;
        fclose(f);
    }

    return record;
}

bool sshd_storage_write(const uint8_t record[SSHD_STORAGE_SIZE]) {
    FILE *f = fopen(key_file, "wb");
    bool ok;

    if (f == NULL) {
        return false;
    }

    ok = fwrite(record, 1, SSHD_STORAGE_SIZE, f) == SSHD_STORAGE_SIZE;
    fclose(f);
    printf("harness: host key created\n");
    return ok;
}

/* ------------------------------------------------------------------------- */
/* TAP interface                                                             */
/* ------------------------------------------------------------------------- */

static int tap_open(const char *name) {
    struct ifreq ifr;
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);

    if (fd < 0) {
        return -1;
    }

    memset(&ifr, 0, sizeof ifr);
    ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);

    if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
        close(fd);
        return -1;
    }

    return fd;
}

static err_t tap_linkoutput(struct netif *netif, struct pbuf *p) {
    uint8_t frame[FRAME_MAX];
    (void) netif;

    if (p->tot_len > sizeof frame) {
        return ERR_BUF;
    }

    pbuf_copy_partial(p, frame, p->tot_len, 0);
    return write(tap_fd, frame, p->tot_len) == p->tot_len ? ERR_OK : ERR_IF;
}

static err_t tap_netif_init(struct netif *netif) {
    static const uint8_t mac[6] = { 0x02, 0x50, 0x49, 0x43, 0x4F, 0x02 };

    netif->name[0] = 't';
    netif->name[1] = 'p';
    netif->output = etharp_output;
    netif->linkoutput = tap_linkoutput;
    netif->mtu = 1500;
    netif->hwaddr_len = 6;
    memcpy(netif->hwaddr, mac, sizeof mac);
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    return ERR_OK;
}

static void tap_poll(int timeout_ms) {
    struct pollfd pfd = { .fd = tap_fd, .events = POLLIN };
    uint8_t frame[FRAME_MAX];

    if (poll(&pfd, 1, timeout_ms) <= 0) {
        return;
    }

    for (;;) {
        ssize_t n = read(tap_fd, frame, sizeof frame);
        struct pbuf *p;

        if (n <= 0) {
            return;
        }

        p = pbuf_alloc(PBUF_RAW, (u16_t) n, PBUF_POOL);
        if (p == NULL) {
            continue;
        }

        pbuf_take(p, frame, (u16_t) n);
        if (net.input(p, &net) != ERR_OK) {
            pbuf_free(p);
        }
    }
}

static void network_start(void) {
    ip4_addr_t addr, mask, gw;

    IP4_ADDR(&addr, 192, 168, 77, 2);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&gw, 192, 168, 77, 1);

    lwip_init();
    netif_add(&net, &addr, &mask, &gw, NULL, tap_netif_init, ethernet_input);
    netif_set_default(&net);
    netif_set_up(&net);
    netif_set_link_up(&net);
}

/* ------------------------------------------------------------------------- */
/* Console application                                                       */
/* ------------------------------------------------------------------------- */

static void console_print(const char *text) {
    usb_ncm_sshd_write((const uint8_t *) text, (uint32_t) strlen(text));
}

static void console_greet_new_sessions(void) {
    static uint32_t sessions_seen;
    char fingerprint[USB_NCM_SSHD_FINGERPRINT_SIZE];

    if (usb_ncm_sshd_get_stats()->sessions == sessions_seen) {
        return;
    }

    sessions_seen = usb_ncm_sshd_get_stats()->sessions;
    usb_ncm_sshd_host_key_fingerprint(fingerprint);
    console_print("harness console, host key ");
    console_print(fingerprint);
    console_print("\r\n> ");
}

/* FLOOD: more output than the channel window or any buffer holds, so the
 * client only gets all of it if flow control works. Written as ring space
 * allows, across polls. */
#define FLOOD_LINES     400

static int flood_next = -1;
static uint32_t flood_offset;       /* of the current line, already taken */

/* Line FLOOD_LINES is the closing marker and prompt, sent the same way */
static uint32_t flood_line(int index, char *text, size_t size) {
    if (index == FLOOD_LINES) {
        return (uint32_t) snprintf(text, size, "FLOOD END\r\n> ");
    }

    return (uint32_t) snprintf(text, size, "flood %03d %s\r\n", index,
                               "abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz0123456789");
}

static void console_flood(void) {
    char text[128];

    while (flood_next >= 0 && flood_next <= FLOOD_LINES) {
        uint32_t len = flood_line(flood_next, text, sizeof text);

        flood_offset += usb_ncm_sshd_write((const uint8_t *) text + flood_offset, len - flood_offset);
        if (flood_offset < len) {
            return;     /* ring full: the rest goes on a later pass */
        }
        flood_offset = 0;
        flood_next++;
    }

    flood_next = -1;
}

/* Echo each key; at CR, send the line back in capitals */
static void console_echo(void) {
    static char line[128];
    static size_t line_len;
    int c;

    while ((c = usb_ncm_sshd_read_char()) >= 0) {
        if (c == '\r' || c == '\n') {
            line[line_len] = '\0';
            if (strcmp(line, "LOGOUT") == 0) {
                console_print("\r\nbye\r\n");
                usb_ncm_sshd_logout();
                line_len = 0;
                continue;
            }
            /* Logout with more output queued than the 2 KB output buffer
             * holds: the session end must wait for room, not be dropped */
            if (strcmp(line, "BIGLOGOUT") == 0) {
                console_print("\r\n");
                for (int i = 0; i < 30; i++) {
                    console_print("big logout output line, 100 bytes long, padded out to that length..........\r\n");
                }
                console_print("bye\r\n");
                usb_ncm_sshd_logout();
                line_len = 0;
                continue;
            }
            if (strcmp(line, "FLOOD") == 0) {
                console_print("\r\n");
                flood_next = 0;
                line_len = 0;
                continue;
            }
            console_print("\r\nECHO: ");
            for (size_t i = 0; i < line_len; i++) {
                line[i] = (char) toupper((unsigned char) line[i]);
            }
            console_print(line);
            console_print("\r\n> ");
            line_len = 0;
        } else if (line_len < sizeof line - 1) {
            uint8_t byte = (uint8_t) c;

            line[line_len++] = (char) c;
            usb_ncm_sshd_write(&byte, 1);
        }
    }
}

/* ------------------------------------------------------------------------- */

static void print_stats(void) {
    const usb_ncm_sshd_stats_t *s = usb_ncm_sshd_get_stats();

    printf("harness: connections %u refused %u sessions %u auth_failures %u protocol_errors %u "
           "handshake_ms %u sent %u received %u tx_dropped %u\n",
           s->connections, s->refused, s->sessions, s->auth_failures, s->protocol_errors, s->handshake_ms,
           s->bytes_sent, s->bytes_received, s->tx_dropped);
}

static void on_sigterm(int sig) {
    (void) sig;
    stop_requested = 1;
}

int main(int argc, char **argv) {
    static uint8_t password_sha256[32];
    static const char password[] = "secret";
    char fingerprint[USB_NCM_SSHD_FINGERPRINT_SIZE];
    usb_ncm_sshd_config_t config = { .user = "pico", .password_sha256 = password_sha256 };
    int seconds = argc > 3 ? atoi(argv[3]) : 60;
    uint32_t end;

    if (argc < 3) {
        fprintf(stderr, "usage: %s TAP_NAME KEY_FILE [SECONDS]\n", argv[0]);
        return 2;
    }

    key_file = argv[2];
    tap_fd = tap_open(argv[1]);
    if (tap_fd < 0) {
        fprintf(stderr, "harness: cannot open TAP %s: %s\n", argv[1], strerror(errno));
        return 1;
    }

    network_start();
    sshd_sha256((const uint8_t *) password, sizeof password - 1, password_sha256);

    if (!usb_ncm_sshd_init(&config)) {
        fprintf(stderr, "harness: usb_ncm_sshd_init failed\n");
        return 1;
    }

    usb_ncm_sshd_host_key_fingerprint(fingerprint);
    printf("harness: listening, host key %s\n", fingerprint);
    fflush(stdout);

    signal(SIGTERM, on_sigterm);
    end = sys_now() + (uint32_t) seconds * 1000u;
    while ((int32_t) (sys_now() - end) < 0 && !stop_requested) {
        tap_poll(2);
        sys_check_timeouts();
        usb_ncm_sshd_poll();
        console_greet_new_sessions();
        console_echo();
        console_flood();
    }

    print_stats();
    fflush(stdout);
    return 0;
}
