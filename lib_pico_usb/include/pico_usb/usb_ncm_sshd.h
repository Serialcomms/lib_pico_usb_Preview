/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * An SSH-2 server for the device console: printf() and getchar() through an
 * encrypted, password-protected session, in place of the telnet console.
 *
 *   static const uint8_t password_sha256[32] = { ... };  // printf %s pw | sha256sum
 *
 *   usb_ncm_init(&net, NULL);
 *   usb_ncm_lwip_init(&net, &lwip_config);
 *
 *   usb_ncm_sshd_config_t sshd = {
 *       .user = "pico",
 *       .password_sha256 = password_sha256,
 *   };
 *   usb_ncm_sshd_init(&sshd);                 // before usb_device_init()
 *   usb_ncm_sshd_stdio_init();                // optional: bind stdio
 *   usb_device_init(&device_config);
 *
 *   while (true) {
 *       usb_ncm_lwip_poll();
 *       usb_ncm_sshd_poll();
 *       ...
 *   }
 *
 * Then, from the host: ssh pico@<device address> (rp2350.local needs an mDNS
 * responder in the application, as examples/ssh_server has)
 *
 * ALGORITHMS. Exactly one of each, all in OpenSSH's and PuTTY's defaults:
 *
 *   key exchange  curve25519-sha256 (also as curve25519-sha256@libssh.org)
 *   host key      ecdsa-sha2-nistp256
 *   cipher        aes128-ctr
 *   MAC           hmac-sha2-256
 *   compression   none
 *   user auth     password
 *
 * Strict key exchange (kex-strict-s-v00@openssh.com) is offered and used
 * when the client asks for it. Rekeying is not supported: a client that
 * starts one is disconnected. OpenSSH does so only after gigabytes with
 * this cipher.
 *
 * HOST KEY. Generated on first start and kept in one flash sector (see
 * usb_ncm_sshd_init()), so its fingerprint survives reboots and firmware
 * updates. Check the fingerprint the client shows on first connection
 * against usb_ncm_sshd_host_key_fingerprint(). Anyone with physical access
 * can read the key out of flash (BOOTSEL, picotool, SWD), and the password's
 * unsalted SHA-256 out of the firmware. The library writes no OTP and uses
 * no secure boot; a production device needs them (RP2350 only). See
 * docs/USING.md, section 13, "Security".
 *
 * SESSIONS. One connection at a time; another is refused while it lasts.
 * Login must succeed within PICO_USB_NCM_SSHD_LOGIN_GRACE_MS, with at most
 * PICO_USB_NCM_SSHD_MAX_AUTH_TRIES wrong passwords, each answered after
 * PICO_USB_NCM_SSHD_AUTH_DELAY_MS. The client gets one channel: a shell,
 * with or without a pseudo-terminal. exec, subsystems (sftp), port
 * forwarding and agent forwarding are refused.
 *
 * Bytes pass unchanged in both directions. The stdio binding turns \n into
 * \r\n as the SDK does for every console (PICO_STDIO_DEFAULT_CRLF).
 *
 * TIMING. The handshake's two elliptic-curve operations block the main
 * loop while they run; the USB interrupt does not stop.
 *
 * STACK. mbedTLS runs on the caller's stack. Signing the exchange hash,
 * the deepest path, takes about 1.7 KB below usb_ncm_sshd_poll() on
 * Cortex-M0+ (GCC -fcallgraph-info), seeding the random generator in
 * usb_ncm_sshd_init() about as much, on top of the application's own
 * frames and of interrupts, which on core 0 share the main stack. The
 * SDK's default main stack is 2 KB: raise it (PICO_STACK_SIZE=0x1000,
 * which still fits SCRATCH_Y).
 *
 * CONTEXTS. usb_ncm_sshd_init() and usb_ncm_sshd_poll() call lwIP, so they
 * belong in the main loop with usb_ncm_lwip_poll(). The write and read
 * functions do not call lwIP: they are safe from either core and from
 * interrupts, and never block.
 */

#ifndef PICO_USB_NCM_SSHD_H
#define PICO_USB_NCM_SSHD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pico_usb/usb_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t port;                      /* 0: PICO_USB_NCM_SSHD_PORT */
    const char *user;                   /* login name; used in place */
    const uint8_t *password_sha256;     /* SHA-256 of the password, 32 bytes; used in place */
    bool no_replay;                     /* true: discard output from before the session */
} usb_ncm_sshd_config_t;

typedef struct {
    uint32_t connections;               /* TCP connections accepted */
    uint32_t refused;                   /* refused while another was open */
    uint32_t sessions;                  /* logins that reached a shell */
    uint32_t auth_failures;             /* wrong user or password */
    uint32_t protocol_errors;           /* connections dropped for a protocol fault */
    uint32_t handshake_ms;              /* duration of the last key exchange */
    uint32_t bytes_sent;                /* console bytes, before encryption */
    uint32_t bytes_received;
    uint32_t tx_dropped;                /* output lost because the session was too slow */
    uint32_t tx_overwritten;            /* output lost from the history before a session */
} usb_ncm_sshd_stats_t;

/* Load the host key, creating it on first use, and open the listener.
 * After usb_ncm_lwip_init() and before usb_device_init(): creating the key
 * writes flash, which the USB interrupt (running from flash) must not see.
 * Likewise before multicore_launch_core1(), unless core 1 has been set up
 * for flash_safe_execute() (flash_safe_execute_core_init()).
 * user and password_sha256 are required. Returns false if the key cannot
 * be loaded or stored, or the listener cannot open.
 *
 * The key sector defaults to one below the SDK's Bluetooth storage, clear
 * of the RP2350-E10 sector; override with PICO_USB_NCM_SSHD_KEY_OFFSET
 * (an offset from the start of flash, sector aligned). It is checked not
 * to overlap the program. */
bool usb_ncm_sshd_init(const usb_ncm_sshd_config_t *config);

/* Run the protocol and move console output to the client. From the main
 * loop, after usb_ncm_lwip_poll(). */
void usb_ncm_sshd_poll(void);

/* A logged-in client has a shell open */
bool usb_ncm_sshd_connected(void);

/* End the session from the device side, as a shell's exit would: the next
 * poll sends what output it can, then exit status 0, and closes. The
 * client exits normally. Safe from anywhere; does nothing without a
 * session. */
void usb_ncm_sshd_logout(void);

/* Queue output; returns how much was taken. Never blocks. */
uint32_t usb_ncm_sshd_write(const uint8_t *data, uint32_t len);

/* Take input; returns how much was read, 0 if none. Never blocks. */
uint32_t usb_ncm_sshd_read(uint8_t *data, uint32_t len);

/* One byte of input, or -1 if none */
int usb_ncm_sshd_read_char(void);

const usb_ncm_sshd_stats_t *usb_ncm_sshd_get_stats(void);

/* The host key fingerprint as OpenSSH shows it: "SHA256:" and 43 base64
 * characters. buf needs USB_NCM_SSHD_FINGERPRINT_SIZE bytes. Empty before
 * a successful usb_ncm_sshd_init(). */
#define USB_NCM_SSHD_FINGERPRINT_SIZE   51
void usb_ncm_sshd_host_key_fingerprint(char *buf);

/* Bind the Pico SDK's stdio to the console, as usb_ncm_telnet_stdio_init()
 * does for telnet: output never blocks, and a blocking read on the main
 * loop's core keeps lwIP running while it waits. */
bool usb_ncm_sshd_stdio_init(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_NCM_SSHD_H */
