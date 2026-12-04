/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * An SSH-2 client on the device's lwIP stack: run a command on, or open a
 * shell on, an SSH server reachable over the USB Ethernet link.
 *
 *   usb_ncm_init(&net, NULL);
 *   usb_ncm_lwip_init(&net, &lwip_config);
 *   usb_device_init(&device_config);
 *
 *   usb_ncm_ssh_config_t ssh = {
 *       .server_ip = { 192, 168, 7, 1 },
 *       .user      = "pi",
 *       .password  = "secret",
 *       .command   = "uname -a",          // NULL for an interactive shell
 *       .host_key_sha256 = pinned_fingerprint,   // or verify_host_key
 *   };
 *   usb_ncm_ssh_connect(&ssh);
 *
 *   while (true) {
 *       usb_ncm_lwip_poll();
 *       usb_ncm_ssh_poll();                // handshake, then the channel
 *       uint8_t buf[128];
 *       uint32_t n = usb_ncm_ssh_read(buf, sizeof buf);
 *       ...
 *   }
 *
 * WHAT IS SUPPORTED. One connection at a time, to one server, with exactly
 * these algorithms (the client offers no others, and a server that lacks
 * one of them is refused):
 *
 *   key exchange  curve25519-sha256
 *   host key      ecdsa-sha2-nistp256   (RSA and Ed25519 host keys are not
 *                                        supported by the mbedTLS build)
 *   cipher        aes128-ctr
 *   MAC           hmac-sha2-256
 *   compression   none
 *   user auth     password
 *   channel       one session channel: exec (a command) or shell (with a
 *                 pseudo-terminal of 80x24)
 *
 * Not supported: public-key and keyboard-interactive authentication, port
 * forwarding, SFTP and SCP, agent forwarding, X11, and rekeying (below). Any
 * server that offers only the algorithms above, and accepts password logins,
 * will work; the one that most often does not is a server with its ECDSA host
 * key disabled, which needs the key type added to the server.
 *
 * HOST KEYS. Every connection must be authenticated against a host key the
 * application trusts. Set host_key_sha256 to the SHA-256 of the server's key
 * blob (the fingerprint), or set verify_host_key to a function that decides.
 * With neither set, the connection is refused: there is no trust on first
 * use. The key is also checked against the server's signature over the
 * exchange hash, so a fingerprint match alone is not taken as proof.
 *
 * STDERR. Output on the channel's stderr (extended data) is delivered
 * through usb_ncm_ssh_read() together with stdout, as a terminal would show it.
 *
 * CONTEXTS. Everything here runs on lwIP, so every function, including
 * usb_ncm_ssh_connect(), must be called from the main loop, with
 * usb_ncm_lwip_poll(). Nothing blocks.
 *
 * user, password and command are used in place, not copied: keep them
 * valid until the state is CLOSED or FAILED.
 *
 * Rekeying is not supported. A server that starts a re-exchange ends the
 * connection with an error; OpenSSH does so by default only after gigabytes
 * of data with this cipher.
 */

#ifndef PICO_USB_NCM_SSH_H
#define PICO_USB_NCM_SSH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pico_usb/usb_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bytes of channel data the server may send ahead of the application
 * reading them. Also the channel's receive window. */
#ifndef PICO_USB_NCM_SSH_RX_BUFFER_SIZE
#define PICO_USB_NCM_SSH_RX_BUFFER_SIZE 4096
#endif

typedef enum {
    USB_NCM_SSH_IDLE = 0,       /* no connection; usb_ncm_ssh_connect() may be called */
    USB_NCM_SSH_CONNECTING,     /* TCP connect and version exchange */
    USB_NCM_SSH_HANDSHAKE,      /* key exchange: the host key is checked here */
    USB_NCM_SSH_AUTHENTICATING, /* password authentication */
    USB_NCM_SSH_OPENING,        /* channel open and exec / shell request */
    USB_NCM_SSH_OPEN,           /* the channel is up: read and write */
    USB_NCM_SSH_CLOSED,         /* ended normally (remote close or disconnect) */
    USB_NCM_SSH_FAILED,         /* ended with an error; see usb_ncm_ssh_error() */
} usb_ncm_ssh_state_t;

typedef struct {
    uint8_t server_ip[4];       /* IPv4 address of the server on the link */
    uint16_t port;              /* 0: 22 */
    const char *user;           /* required */
    const char *password;       /* required; password authentication only */
    const char *command;        /* NULL: interactive shell; else run this command */

    /* Host key trust, either or both. The connection is accepted when the
     * SHA-256 of the server's host key blob matches host_key_sha256, or when
     * verify_host_key returns true for that blob. */
    const uint8_t *host_key_sha256;                                 /* 32 bytes, or NULL */
    bool (*verify_host_key)(const uint8_t *key_blob, size_t key_len, void *arg);
    void *arg;

    uint32_t handshake_timeout_ms;  /* 0: 30000 */
} usb_ncm_ssh_config_t;

/* Starts a connection. Returns false if one is already in progress or the
 * configuration is unusable (no user, no password, no way to trust the host).
 * The result is seen through usb_ncm_ssh_state(). */
bool usb_ncm_ssh_connect(const usb_ncm_ssh_config_t *config);

/* Drives the handshake and the channel, and sends what is queued. Main loop. */
void usb_ncm_ssh_poll(void);

usb_ncm_ssh_state_t usb_ncm_ssh_state(void);

/* Human-readable reason the connection failed or closed, or NULL. */
const char *usb_ncm_ssh_error(void);

/* Writes application data to the channel's stdin. Returns the number of
 * bytes taken, which is less than len when the server's window or the
 * transmit buffer is full. Main loop; does not block. */
uint32_t usb_ncm_ssh_write(const uint8_t *data, uint32_t len);

/* Reads channel output (stdout and stderr). Returns the number of bytes
 * copied. Main loop; does not block. */
uint32_t usb_ncm_ssh_read(uint8_t *data, uint32_t len);

/* Exit status of the command, once the server has sent it; -1 before that
 * or for a shell that has not exited. */
int usb_ncm_ssh_exit_status(void);

/* Sends a close to the server and drops the TCP connection. Safe in any
 * state. */
void usb_ncm_ssh_disconnect(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_NCM_SSH_H */
