# Using lib_pico_usb

Adding the library to a project, the class APIs, configuration, and
interrupt context. Abbreviations are in the [glossary](GLOSSARY.md).

Contents:

1. [Adding it to a project](#1-adding-it-to-a-project)
2. [Serial port](#2-serial-port)
3. [HID](#3-hid)
4. [USB Ethernet, raw frames](#4-usb-ethernet-raw-frames)
5. [TCP/IP on the device](#5-tcpip-on-the-device)
6. [Configuration](#6-configuration)
7. [Interrupt context](#7-interrupt-context)
8. [Choosing the core for USB interrupts](#8-choosing-the-core-for-usb-interrupts)
9. [Rebooting](#9-rebooting)
10. [Starting up without timing assumptions](#10-starting-up-without-timing-assumptions)
11. [Console over the network](#11-console-over-the-network)
12. [SSH client](#12-ssh-client)
13. [SSH console server](#13-ssh-console-server)
14. [Mass storage](#14-mass-storage)

---

## 1. Adding it to a project

```cmake
set(SKIP_TINYUSB 1)                 # before include(pico_sdk_import.cmake)
include(pico_sdk_import.cmake)
...
add_subdirectory(path/to/lib_pico_usb)

target_link_libraries(my_app pico_stdlib pico_usb_cdc)   # and/or pico_usb_hid,
                                                         # pico_usb_ncm,
                                                         # pico_usb_ncm_lwip,
                                                         # pico_usb_msc_flash

pico_enable_stdio_usb(my_app 0)     # must be off: that would pull in TinyUSB
pico_enable_stdio_uart(my_app 0)    # off if printf should go over USB only
```

`SKIP_TINYUSB` is optional but recommended: the SDK then leaves TinyUSB out
entirely, and a stray `pico_enable_stdio_usb(my_app 1)` is ignored rather
than linking a second USB stack. All the examples set it.

Register class instances, then call `usb_device_init()`. Registering
several gives a composite device; interface and endpoint numbers, string
indices and the interface association descriptors Windows needs are worked
out by the core.

## 2. Serial port

```c
#include "pico_usb/usb_device.h"
#include "pico_usb/usb_cdc.h"

static usb_cdc_t serial;

int main(void) {
    static const usb_device_config_t config = {
        .vendor_id = 0x2E8A, .product_id = 0x000A, .device_version = 0x0100,
        .manufacturer = "Me", .product = "My device", .max_power_ma = 100,
    };

    usb_cdc_init(&serial, NULL);        // register class instances first
    usb_cdc_stdio_init(&serial);        // optional: bind printf / getchar
    usb_device_init(&config);           // then start the device

    while (true) {
        if (usb_cdc_connected(&serial)) {
            printf("hello\n");
        }
        sleep_ms(1000);
    }
}
```

`usb_cdc_connected()` is true while the port is open (DTR set) and the bus
is not suspended. stdio output waits for room only while it is true.

## 3. HID

```c
static usb_hid_t gamepad;

static const usb_hid_config_t hid_config = {
    .report_descriptor = report_descriptor,
    .report_descriptor_length = sizeof(report_descriptor),
    .poll_interval_ms = 10,
    .in_packet_size = sizeof(my_report_t),
};

usb_hid_init(&gamepad, &hid_config);
usb_device_init(&config);
...
if (usb_hid_ready(&gamepad)) {
    usb_hid_send_report(&gamepad, 0, &report, sizeof(report));
}
```

## 4. USB Ethernet, raw frames

```c
static usb_ncm_t net;

usb_ncm_init(&net, NULL);               // MAC from the board's unique id
usb_device_init(&config);
...
uint8_t frame[PICO_USB_NCM_MTU];

while (usb_ncm_frame_available(&net)) {
    uint16_t len = usb_ncm_read_frame(&net, frame, sizeof(frame));
    ...                                 // handle it, maybe reply
    usb_ncm_write_frame(&net, reply, reply_len);
}
```

The host loads its in-box NCM driver on Linux, macOS and Windows. Frames
can also be taken in the interrupt through a callback. Either way, when
there is nowhere to put a frame the host is NAKed rather than the frame
dropped. `examples/ncm_raw` answers ARP and ping by hand with this API.

## 5. TCP/IP on the device

`pico_usb_ncm_lwip` puts lwIP on the frames. By default the device takes a
DHCP lease from the host's network, as `ncm_ntp` and `ncm_http` do. With a
fixed address (`PICO_USB_NCM_LWIP_ADDRESSING=0`, as `ssh_client` uses):

```c
#include "pico_usb/usb_ncm_lwip.h"

static usb_ncm_t net;

static const usb_ncm_lwip_config_t lwip_config = {
    .address = { 192, 168, 7, 1 },      // netmask 255.255.255.0, no gateway
    .hostname = "pico-ncm",
};

usb_ncm_init(&net, NULL);
usb_ncm_lwip_init(&net, &lwip_config);   // installs its own callbacks
usb_device_init(&config);

while (true) {
    usb_ncm_lwip_poll();                // frames in, lwIP's timers, link state
    ...                                 // the rest of the application
}
```

**Fetch lwIP first.** It is an SDK submodule, and without it CMake reports
lwIP as missing rather than un-fetched:

```sh
git -C $PICO_SDK_PATH submodule update --init lib/lwip
```

**`NO_SYS=1`.** lwIP has no locking, so every lwIP call must come from the
main loop, never an interrupt. `usb_ncm_lwip_poll()` uses the polled frame
API for this reason. Anything that blocks the main loop stalls the network;
frames are held and the host NAKed, not lost.

**lwIP consumes frames; it does not own the interface.** Every received
frame goes to an optional `claim_frame` callback first, and only unclaimed
frames reach lwIP. That lets an application handle non-IP protocols such as
DECnet or LAT. Claiming everything with `no_netif` set gives a raw frame
bridge with no stack.

**SNTP and DHCP option 42.** NTP servers from the lease are off by
default, because lwIP then calls `dhcp_set_ntp_servers()`, which only an
SNTP client defines. An application with SNTP turns them on in a header
named by `PICO_USB_NCM_LWIPOPTS_EXTRA`, as `examples/ncm_ntp` does:

```c
#undef LWIP_DHCP_GET_NTP_SRV
#define LWIP_DHCP_GET_NTP_SRV       1
```

The library's `lwipopts.h` comments every non-default option and lists what
to raise for throughput. lwIP costs about 36 KB flash and 29 KB RAM, so
`pico_usb_ncm` and `pico_usb_ncm_lwip` are separate targets.

## 6. Configuration

Every option in `include/pico_usb/usb_config.h` can be overridden from
CMake. The table lists the ones most often changed; `usb_config.h`
documents them all.

```cmake
target_compile_definitions(my_app PRIVATE
    PICO_USB_CDC_TX_BUFFER_SIZE=4096
    PICO_USB_CDC_RESET_TO_BOOTSEL_ON_1200_BAUD=1
)
```

| Option | Default | Purpose |
|---|---|---|
| `PICO_USB_CDC_TX_BUFFER_SIZE` / `RX_BUFFER_SIZE` | 1024 | Ring buffer sizes (powers of two) |
| `PICO_USB_CDC_MANUAL_SERIAL_STATE` | 0 | 0: DCD and DSR follow DTR; 1: the application sends them |
| `PICO_USB_CDC_RESET_TO_BOOTSEL_ON_1200_BAUD` | 0 | 1: reboot to BOOTSEL when the port is closed at 1200 baud |
| `PICO_USB_CDC_STDIO_WRITE_TIMEOUT_MS` | 500 | How long `printf` waits for buffer space while the port is open |
| `PICO_USB_NCM_NTB_IN_SIZE` / `OUT_SIZE` | 2048 | NCM transfer block sizes; the main throughput lever |
| `PICO_USB_NCM_TX_QUEUE_SIZE` | 2048 | Frames waiting to be packed (power of two); match `NTB_IN_SIZE` |
| `PICO_USB_NCM_MTU` | 1514 | Largest Ethernet frame carried |
| `PICO_USB_NCM_HOST_PACKET_FILTER` | 1 | Act on `SET_ETHERNET_PACKET_FILTER`; 0 forwards every frame |
| `PICO_USB_NCM_LINK_UP_ON_CONFIGURE` | 1 | Report link up to the host as soon as it configures the device. Once `usb_ncm_set_link_up()` has been called, its last value is used instead, on every later configuration |
| `PICO_USB_NCM_LWIP_FRAMES_PER_POLL` | 8 | Frames `usb_ncm_lwip_poll()` takes per call |
| `PICO_USB_NCM_LWIP_ADDRESSING` | 2 | 0 static, 2 DHCP client. 1 (DHCP server) is retired and fails the build |
| `PICO_USB_NCM_LWIP_DROP_IPV6` | 1 | Discard IPv6 before the stack; `claim_frame` still sees it |
| `PICO_USB_NCM_LWIP_WATCH_LINK` | 0 | Diagnostic: report whether the host has bridged the link |
| `PICO_USB_NCM_TELNET_PORT` | 23 | Network console's TCP port |
| `PICO_USB_NCM_TELNET_TX_BUFFER_SIZE` | 4096 | Console output buffer; also the history replayed on connect |
| `PICO_USB_NCM_TELNET_RX_BUFFER_SIZE` | 256 | Console input buffer |
| `PICO_USB_NCM_SSHD_PORT` | 22 | SSH console's TCP port |
| `PICO_USB_NCM_SSHD_TX_BUFFER_SIZE` | 4096 | SSH console output buffer; also the history replayed after login |
| `PICO_USB_NCM_SSHD_RX_BUFFER_SIZE` | 256 | SSH console input buffer, and the channel window offered |
| `PICO_USB_NCM_SSHD_MAX_PACKET` | 4096 | Largest SSH packet accepted; bounds the input buffer |
| `PICO_USB_NCM_SSHD_LOGIN_GRACE_MS` | 30000 | Time from connecting to login |
| `PICO_USB_NCM_SSHD_MAX_AUTH_TRIES` | 3 | Wrong passwords per connection |
| `PICO_USB_NCM_SSHD_AUTH_DELAY_MS` | 1000 | Delay before each wrong password is answered |
| `PICO_USB_REBOOT_DISCONNECT_MS` | 600 | How long `usb_device_reboot()` stays disconnected before rebooting |
| `PICO_USB_DETACH_TIMEOUT_MS` | 1000 | Longest an orderly disconnect waits for the host to collect the goodbyes |
| `PICO_USB_NCM_DETACH_LINK_MS` | 500 | NCM: dwell after link down while the data interface stays selected |
| `PICO_USB_MAX_CLASS_INSTANCES` | 4 | Class instances per device |
| `PICO_USB_IRQ_PRIORITY` | SDK default | USB interrupt priority |
| `PICO_USB_RP2040_E15_FIX` | 1 on RP2040 | Bulk IN babble workaround for Pi 4 hubs |

The 2048-byte NCM defaults hold one frame each. For throughput, the
measured optimum is `NTB_IN 8192 / NTB_OUT 4096 / TX_QUEUE 8192`; see
[EXAMPLES.md](EXAMPLES.md), *ncm_iperf*.

## 7. Interrupt context

All callbacks (`configured`, `rx_available`, `line_state_changed`,
`get_report`, ...) run in the USB interrupt: keep them short and never
block. The data functions (`usb_cdc_write()`, `usb_cdc_read()`,
`usb_hid_send_report()`, `usb_ncm_read_frame()`, `usb_ncm_write_frame()`)
are safe from thread code on either core and from the callbacks. Where a
ring has more than one writer, or the interrupt clears it, the driver holds
a short cross-core lock (a hardware spin lock, interrupts masked) around
the copy; no callback is ever called with it held.

## 8. Choosing the core for USB interrupts

USB interrupts run on the core that calls `usb_device_init()`. To keep
core 0 free, initialise on core 1.

If core 1 has other work, call `usb_device_init()` at the start of the
core 1 function and link `pico_multicore`:

```c
static void core1_entry(void) {
    usb_device_init(&device_config);    /* USB interrupts now run on core 1 */

    for (;;) {
        /* other core 1 work, or __wfi() */
    }
}

int main(void) {
    usb_cdc_init(&serial, NULL);        /* register classes first, on core 0 */
    usb_cdc_stdio_init(&serial);
    multicore_launch_core1(core1_entry);
    ...
}
```

If core 1 is otherwise unused, link `pico_usb_multicore` and call
`usb_device_init_on_core1(&device_config)` instead. It launches core 1,
which initialises the device and sleeps between interrupts. It also sets
core 1 up as a `flash_safe_execute()` lockout victim, so that flash writes
on core 0 (the flash disk, the SSH host key) can stop it running from
flash. A `core1_entry()` of the application's own that services USB should
call `flash_safe_execute_core_init()` first for the same reason.

Either way the public API works from both cores, and
`usb_device_get_irq_core()` reports which core has the interrupt. Every USB
interrupt ends with `__sev()`, so a main loop on the other core sleeping in
`__wfe()` still wakes on data. `cdc_serial` builds either way:
`cmake -DUSB_IRQ_CORE=1 ...`.

## 9. Rebooting

`usb_device_reboot(to_bootsel)` disconnects in an orderly way, waits
`PICO_USB_REBOOT_DISCONNECT_MS` (600 ms), then reboots into BOOTSEL or the
application. A bare `watchdog_reboot()` or `reset_usb_boot()` drops the
pull-up for only a few milliseconds, which a hub can miss, leaving the host
holding the old device while the new one fails to enumerate.

The orderly part, also available alone as `usb_device_orderly_disconnect()`,
tells the host each function is going before the pull-up drops:

| Class | Goodbye | Done when |
|---|---|---|
| CDC | `SERIAL_STATE` with DCD and DSR off | the host has taken it |
| NCM | `NETWORK_CONNECTION` link down | the host has taken it, then the data interface is deselected or `PICO_USB_NCM_DETACH_LINK_MS` (500 ms) has passed |
| MSC | commands needing the medium answer NOT READY (medium not present) | the command in progress has its CSW collected, and the cache is written back |

The host's terminal sees the line hang up and its network manager takes
the interface down, rather than either finding the device gone
mid-session. Until the disconnect, `usb_cdc_set_serial_state()` and
`usb_ncm_set_link_up()` cannot raise the signals again, and nor can the
host raising DTR. The wait is capped at `PICO_USB_DETACH_TIMEOUT_MS`
(1000 ms). Against a host that keeps the NCM data interface selected
after a link loss, an NCM reboot takes about 1.1 s; against one that
deselects it, or for a CDC-only device, about 0.6 s.

Bulk-Only Transport has no way to notify the host, so MSC's goodbye is
seen only by a command the host sends during the wait; what matters is
that nothing written is lost. The cache is written back on every poll, so
a host that stops half-way through a command delays the reboot to the
timeout without costing earlier writes.

There is nobody to tell, and the goodbyes are skipped, before enumeration
and while suspended. A mass storage cache is then not written back by the
disconnect: call `usb_msc_sync()` first, as `examples/msc_flash` does. There is no way to wait for the answer from an
interrupt handler, so a reboot from one is a plain disconnect; that
includes `usb_device_reboot_after_status()` below. Do not call either with
interrupts disabled on the core that services the USB interrupt.

It works from either core. The other core keeps running during the wait,
so stop any flash writes first.

Inside a class driver's `control_request()`, call
`usb_device_reboot_after_status()` instead: the reboot then waits until the
host's request has completed. The CDC 1200-baud BOOTSEL reset uses this.

## 10. Starting up without timing assumptions

Wait on states, not on time, and treat each as something that can be lost
again (bus reset, adapter disabled, port closed):

1. **Device ready.** Set `defer_connect = true` in `usb_device_config_t`,
   finish slow local setup, then call `usb_device_connect()`. The host
   sees nothing until then.
2. **Configured.** The `configured` device callback, or
   `usb_device_is_configured()`.
3. **Class ready.** NCM: `usb_ncm_data_enabled()` (lwIP starts DHCP here
   by itself). CDC: `usb_cdc_connected()` or `line_state_changed`.

Do not make one interface wait for another: the network should not wait
for the console to be opened. Poll these states or react to the callbacks,
rather than blocking the main loop.

`cdc_serial` and `ncm_http` use `defer_connect`; `-DUSB_CONNECT_DELAY_MS=N`
inserts a delay standing in for slow setup.

## 11. Console over the network

`pico_usb_ncm_telnet` gives `printf` and `getchar` a TCP connection in place
of a USB serial port, so the device can be a plain network adapter with no
CDC interface. Both modes are tested on hardware with `ncm_http`.

```c
#include "pico_usb/usb_ncm_telnet.h"

usb_ncm_init(&net, NULL);
usb_ncm_lwip_init(&net, &lwip_config);
usb_ncm_telnet_init(NULL);              // listen on PICO_USB_NCM_TELNET_PORT
usb_ncm_telnet_stdio_init();            // optional: bind stdio
usb_device_init(&config);

while (true) {
    usb_ncm_lwip_poll();
    usb_ncm_telnet_poll();              // output to the client
    ...
}
```

From the host: `telnet` to the device's address, or to `rp2350.local` if
the application runs an mDNS responder as `ncm_http` does (the library has
none of its own).

* **Telnet (the default).** The device offers ECHO and SUPPRESS-GO-AHEAD
  on connecting, so the client sends each key as it is pressed and stops
  echoing: Esc and other control keys reach the device unseen, as on a
  serial terminal. Other options are refused. The device does not echo
  input for the application.
* **Raw TCP** (`raw = true` in `usb_ncm_telnet_config_t`), for `nc`.
  Bytes pass unchanged in both directions and nothing is negotiated. A
  telnet client then stays in line mode: nothing is sent until Enter, and
  its local echo shows Esc as `^[`. Press `Ctrl-]` and type
  `mode character` to fix both for the session. With `nc`, use
  `stty raw -echo; nc rp2350.local 23; stty sane`.
* **One client.** A new connection replaces the old one. No
  authentication: keep the port behind the host's NAT.
* **Disconnects.** A client that closes its side (`echo cmd | nc ...`)
  gets the rest of its output first; the device closes after 30 s at most.
  TCP keepalive drops a client that has gone away (about 18 s). The client
  is also dropped when the USB link goes down.
* **Output never blocks.** With no client it is kept as history, oldest
  overwritten, and replayed on connect (`no_replay` turns that off). A
  connected client that cannot keep up loses output; the counters say how
  much.
* **Input is flow controlled.** When the input buffer is full the device
  stops acknowledging and the client holds the rest.
* **Contexts.** `usb_ncm_telnet_init()` and `usb_ncm_telnet_poll()` call
  lwIP: main loop only. Write and read work from either core and from
  interrupts. A blocking `getchar()` on the main loop's core keeps lwIP
  running while it waits. On the main loop, `stdio_flush()` (called by
  the SDK after each `printf()`) sends queued output at once; elsewhere,
  and inside lwIP callbacks, output goes on the next poll.
* **Telnet line ends.** In telnet mode output CR goes as CR LF or CR NUL
  (RFC 854), and 0xFF is doubled.
* **No console before a lease.** Debug the network itself over UART.

`ncm_http` builds with it: `-DHTTP_CONSOLE=telnet`, or `=tcp` for raw.

## 12. SSH client

`pico_usb_ncm_ssh` connects to an SSH server on the link and runs one command
or opens a shell. It needs the SDK's mbedTLS:
`git -C $PICO_SDK_PATH submodule update --init lib/mbedtls`; without it
the target is not defined and CMake says so.

```c
#include "pico_usb/usb_ncm_ssh.h"

static const uint8_t host_key_sha256[32] = { ... };

usb_ncm_ssh_config_t ssh = {
    .server_ip = { 192, 168, 137, 1 },
    .user = "pi",
    .password = password,              // used in place, not copied
    .command = "uname -a",             // NULL: shell with an 80x24 pty
    .host_key_sha256 = host_key_sha256,
};
usb_ncm_ssh_connect(&ssh);

while (true) {
    usb_ncm_lwip_poll();
    usb_ncm_ssh_poll();
    n = usb_ncm_ssh_read(buf, sizeof buf);   // stdout and stderr together
    ...
}
```

* **Algorithms.** curve25519-sha256, ecdsa-sha2-nistp256 host keys,
  aes128-ctr, hmac-sha2-256, password authentication. Nothing else is
  offered. OpenSSH accepts all of them by default; the server needs an
  ECDSA host key and `PasswordAuthentication yes`.
* **Host key.** Pinned by its SHA-256 (`host_key_sha256`) or decided by
  `verify_host_key`. With neither the connection is refused: there is no
  trust on first use. The server's signature over the exchange is checked
  as well. The hex fingerprint, on the server:
  `cut -d' ' -f2 /etc/ssh/ssh_host_ecdsa_key.pub | base64 -d | sha256sum`.
* **One connection, one channel.** No rekeying: a server that starts a
  re-exchange ends the connection with an error (OpenSSH does so only
  after many gigabytes with this cipher). No public-key authentication,
  forwarding, SFTP or SCP.
* **State.** `usb_ncm_ssh_state()` moves through connecting, handshake,
  authenticating, opening and open, and ends `CLOSED` or `FAILED`;
  `usb_ncm_ssh_error()` says why, with the mbedTLS code where there is
  one. `usb_ncm_ssh_exit_status()` gives the command's exit status.
  Output still buffered can be read after the close. Call
  `usb_ncm_ssh_connect()` again to reconnect.
* **Contexts.** Everything calls lwIP: main loop only, `connect` included.
* **Secrets.** A password compiled into the application can be read from
  flash; read it at run time, as `examples/ssh_client` does
  ([Security](#security-what-a-flash-read-reveals)).
* **Size.** On top of an lwIP application: 59 KB of flash on RP2040
  (55 KB on RP2350) and 56 KB of RAM, almost all packet buffers.
  `PICO_USB_NCM_SSH_RX_BUFFER_SIZE` (4096) sets the receive window.
* **mbedTLS configuration.** `lib_pico_usb/ssh/mbedtls_config.h` enables
  only what the client uses. An application that also uses mbedTLS for
  something else, with its own `mbedtls_config.h`, must enable everything
  in that file and put its own directory first on the include path.

## 13. SSH console server

`pico_usb_ncm_sshd` is the telnet console's encrypted, password-protected
alternative: the host runs `ssh pico@<device>` (`rp2350.local` with an mDNS
responder, as `ssh_server` has) and gets `printf` and `getchar`. Needs the
SDK's mbedTLS, as the client does.

```c
#include "pico_usb/usb_ncm_sshd.h"

static const uint8_t password_sha256[32] = { ... };   // printf %s pw | sha256sum

usb_ncm_init(&net, NULL);
usb_ncm_lwip_init(&net, &lwip_config);

usb_ncm_sshd_config_t sshd = {
    .user = "pico",
    .password_sha256 = password_sha256,  // used in place, not copied
};
usb_ncm_sshd_init(&sshd);               // before usb_device_init() and core 1
usb_ncm_sshd_stdio_init();              // optional: bind stdio
usb_device_init(&config);

while (true) {
    usb_ncm_lwip_poll();
    usb_ncm_sshd_poll();
    ...
}
```

* **Algorithms.** curve25519-sha256 (also under its `@libssh.org` name),
  ecdsa-sha2-nistp256 host key, aes128-ctr, hmac-sha2-256, password
  authentication. All are in the defaults of OpenSSH and PuTTY. Strict KEX
  (`kex-strict-s-v00@openssh.com`) is offered and used when the client asks.
* **Host key.** Created on the first start and kept in one flash sector,
  so it survives reboots and UF2 updates. The sector is one below the
  SDK's default Bluetooth storage, which keeps it clear of the RP2350-E10
  sector on A2 silicon and of a `pico_w` application's BTstack bank;
  `PICO_USB_NCM_SSHD_KEY_OFFSET` moves it. `usb_ncm_sshd_init()` refuses a
  sector that overlaps the program. Erasing the sector makes a new key.
* **Before USB and core 1.** Creating the key writes flash. The USB
  interrupt runs from flash, so `usb_ncm_sshd_init()` comes before
  `usb_device_init()`, and before `multicore_launch_core1()` unless core 1
  is set up for `flash_safe_execute()`.
* **Fingerprint.** `usb_ncm_sshd_host_key_fingerprint()` gives it in
  OpenSSH's form (`SHA256:...`), to compare with what the client shows on
  first connection. Anyone with physical access can read the key from
  flash: see [Security](#security-what-a-flash-read-reveals) below.
* **Logins.** One connection at a time; another is refused while it lasts,
  so an unauthenticated client cannot end a session. Login within
  `PICO_USB_NCM_SSHD_LOGIN_GRACE_MS` (30 s), at most
  `PICO_USB_NCM_SSHD_MAX_AUTH_TRIES` (3) wrong passwords, each answered
  after `PICO_USB_NCM_SSHD_AUTH_DELAY_MS` (1 s). The password is compared
  as its SHA-256, in constant time.
* **Session.** One channel, a shell, with or without a pty. exec,
  subsystems (`sftp`), port and agent forwarding are refused. Bytes pass
  unchanged; stdio adds CR before LF as for every console. Output before
  login is kept and replayed after it (`no_replay` turns that off). No
  rekeying: a client that starts one is disconnected (OpenSSH does so only
  after gigabytes with this cipher).
* **Stack.** The handshake's elliptic-curve arithmetic runs on the
  caller's stack: about 1.7 KB below `usb_ncm_sshd_poll()` on Cortex-M0+.
  Raise the SDK's 2 KB default: `PICO_STACK_SIZE=0x1000`, which still fits
  SCRATCH_Y.
* **Timing.** The two elliptic-curve operations of a handshake block the
  main loop while they run; `handshake_ms` in `usb_ncm_sshd_get_stats()`
  gives the last one.
* **Contexts.** As the telnet console: init and poll in the main loop,
  write and read from anywhere.
* **Size.** In `ncm_http`, in place of the telnet console: 53 KB more
  flash on RP2350 and 57 KB on RP2040, most of it mbedTLS, and 9 to
  10 KB more RAM: one 4 KB input and one 2 KB output buffer, besides the
  console rings. Linked together with the client, mbedTLS is counted once.

`usb_ncm_sshd_logout()` ends the session from the device side, as a
shell's exit would: remaining output, exit status 0, then the close.

`examples/ssh_server` is the console on its own, with board, network and
SSH information ([EXAMPLES.md](EXAMPLES.md#8-ssh_server)). `ncm_http`
builds with it too: `-DHTTP_CONSOLE=ssh -DSSH_PASSWORD=...` (`-DSSH_USER`,
default `pico`). Only the password's SHA-256 goes into the firmware, and
the stack is raised to 4 KB.

### Security: what a flash read reveals

Flash can be read by anyone with the board in hand: in BOOTSEL mode with
`picotool save --all`, or over SWD with a debug probe. The library does
not prevent this and never writes OTP; protecting a production device is
left to its maker.

| Stored | Where | A flash read gives |
|---|---|---|
| Server host key (ECDSA P-256 private key) | Its flash sector, unencrypted | The key: the reader can pose as that device to clients that trust its fingerprint. Created on the device, so one device's key only. Erasing the sector makes a new key; clients must then accept the new fingerprint. |
| Server password | SHA-256 in the firmware image, unsalted | Material for offline guessing, fast for a short or common password. The same password gives the same hash on every device. |
| Server password, plaintext | `CMakeCache.txt` in the build directory (`-DSSH_PASSWORD`) | Not on the device, but readable by anyone with access to the build machine or a copied build directory. |
| Client password | Wherever the application keeps it (`examples/ssh_client` reads it from the console at run time and keeps none) | Whatever the application compiled in. |
| Client's pinned server fingerprint | The firmware image | Nothing secret: the fingerprint is public. |

What follows for a device in use:

* **Passwords.** Use a long, unique password per device or per batch, and
  treat a build directory as holding it in plaintext.
* **Lost or exposed devices.** Treat the host key and password as known:
  erase the key sector and rebuild with a new password, or retire the
  device.
* **RP2040.** No hardware protection of flash contents is available.
* **RP2350.** Secure boot, disabling debug access and BOOTSEL readout, and
  keys held in read-locked OTP can protect flash contents. All of these
  write OTP, which is permanent, and they are outside the scope of this
  library: see the RP2350 datasheet, "Security", and the Pico SDK
  documentation on signed and encrypted binaries. Production builds that
  carry the SSH server should use them.


## 14. Mass storage

`pico_usb_msc` is a USB disk: one logical unit over Bulk-Only Transport
with the SCSI command set, driven by every host's in-box driver. The medium
is a table of callbacks; `pico_usb_msc_flash` supplies one in the board's
own flash.

```c
#include "pico_usb/usb_msc.h"
#include "pico_usb/usb_msc_flash.h"

static usb_msc_t msc;
static usb_msc_flash_t disk;            // 4 KB: the sector cache

usb_msc_config_t config = {
    .vendor = "RPi", .product = "Pico flash disk", .revision = "1.0",
};
usb_msc_medium_t medium;

usb_msc_init(&msc, &config);           // false: no async context to be had
if (usb_msc_flash_init(&disk)) {        // formats FAT12 if blank
    usb_msc_flash_medium(&disk, &medium);
    usb_msc_insert(&msc, &medium);
}
usb_device_init(&device_config);
// nothing to call from the main loop
```

* **Placement.** `PICO_USB_MSC_FLASH_SIZE` (512 KB) ending at the SSH host
  key sector, below the Bluetooth bank and, on RP2350 with A2 support, the
  RP2350-E10 sector. A UF2 update leaves it alone; `usb_msc_flash_init()`
  refuses a disk that overlaps the program. `PICO_USB_MSC_FLASH_OFFSET`
  places it elsewhere.
* **Writes.** One 4 KB sector is cached in RAM. It is written back when a
  write moves to another sector, after `PICO_USB_MSC_IDLE_FLUSH_MS`
  (200 ms) without writes, on SYNCHRONIZE CACHE, a WRITE with FUA, an
  eject, `usb_msc_sync()` and an orderly disconnect (`usb_device_reboot()`
  from thread context). An unchanged sector is skipped; one whose bits
  only go from 1 to 0 is programmed without an erase. Linux never sends
  SYNCHRONIZE CACHE to a USB disk, so the idle write-back bounds what
  pulling the cable loses.
* **The flash work.** Loading a sector for a write and writing one back
  are done by a worker in an async context (`pico/async_context.h`), woken
  from the USB interrupt; the host is NAKed meanwhile. By default the
  driver creates a threadsafe-background context on the core that calls
  `usb_msc_init()`: the worker runs in a low-priority interrupt there, and
  the idle write-back is an alarm, so it happens with the bus suspended
  too. `config.context` takes the application's own context instead (the
  Pico W's `cyw43_arch` one, say); a poll context then needs
  `async_context_poll()` in the main loop. The default context claims a
  user IRQ and uses the default alarm pool.
* **Flash writes elsewhere.** Another flash write on the context's core -
  the application's own `flash_safe_execute()` - should go through the
  context (`async_context_execute_sync()`), as BTstack's does. One that
  holds the lockout when the worker wants it makes the worker's write-back
  wait; the sector is kept and tried again, not lost.
* **Interrupts.** Writing back stops this core's interrupts for the erase:
  45 ms typical, 400 ms worst case for W25Q-type flash. The other core is
  locked out through `flash_safe_execute()`. `usb_device_init_on_core1()`
  sets core 1 up for that; core 1 launched by the application must call
  `flash_safe_execute_core_init()`, or writes fail with a write error.
* **RP2350 partitions.** Reads use the untranslated XIP window, so the
  disk is found at its physical offset whatever partition the program
  runs from.
* **Write protect.** `usb_msc_set_read_only()` switches it at run time
  (`PICO_USB_MSC_FLASH_READ_ONLY` sets the start): writes back, sets the
  write-protect bit MODE SENSE reports, refuses WRITE with DATA PROTECT,
  and raises UNIT ATTENTION so the host reads the bit again. SCSI gives the
  host no command to set it; it is the device's to report. Unmount on the
  host first: a file system mounted for writing does not expect its
  writes to start failing.
* **Desktop eject and power off.** Neither is a device fault.
  * **Eject** in the Linux Files sidebar unmounts the disk and ejects the
    medium (`detected capacity change from N to 0`). USB stays connected
    and the serial port keeps working. `usb_msc_insert()` puts the disk
    back (the `i` key in `flash_files`).
  * **Power Off** is udisks' power-off: SYNCHRONIZE CACHE, START STOP
    UNIT, then a write to the device's sysfs `remove`. The kernel then
    disables the hub port, which takes the whole device off the host,
    serial port included, until a replug or a connect change.
  * **`PICO_USB_MSC_RECONNECT_MS`** gives that connect change. It is off
    by default, because an ejected disk should stay ejected. When it is
    set, a suspend that starts within `PICO_USB_MSC_RECONNECT_ARM_MS`
    (5 s) of a host stop or eject, and lasts `PICO_USB_MSC_RECONNECT_MS`
    (e.g. 1000), is taken as a power-off. The device then:
    1. drops its pull-up for `PICO_USB_MSC_RECONNECT_GAP_MS` (500 ms);
    2. puts the disk back;
    3. connects again.

    Linux enumerates the device afresh. If the old serial port was still
    open, it comes back under a new name. An ordinary suspend, with no
    stop before it, is left alone.
* **"Writing data… should not be unplugged" on eject.** This is expected,
  even when no file was changed.
  * **Why a block is written.** Linux sets the FAT dirty bit (boot sector
    byte 37) when it mounts the volume read-write, and clears it on a
    clean unmount. Every eject therefore writes one block, then sends
    SYNCHRONIZE CACHE.
  * **Why the desktop warns.** GNOME (gvfs) shows the warning when an
    unmount takes longer than about 1.5 s. The device's write-back, one
    sector erase and program, is normally well inside that. A password
    prompt for the eject (polkit) counts towards the time, so the warning
    appears even when nothing was written. "Can be safely unplugged"
    follows when the unmount completes. A remote desktop session asks
    for that password on every eject: [HOST_LINUX.md](HOST_LINUX.md),
    section 3, has a polkit rule that removes the prompt.
  * **When the bit stays set.** The dirty bit stays set only when the
    disk goes away while the host still has it mounted: an application
    eject, a device reboot, or a pulled cable. `fsck.fat -a` on the
    unmounted disk clears it.
* **Orderly reboot.** `usb_device_reboot()` finishes the command in
  progress, refuses new ones and writes back before the device goes
  (section 9).
* **Medium changes.** `usb_msc_eject()` writes back and removes the disk;
  `usb_msc_insert()` gives it back, reported to the host as UNIT
  ATTENTION. A host eject (START STOP UNIT) can be undone by the host; an
  application eject cannot. `usb_msc_flash_format()` writes an empty
  FAT12 file system on an ejected disk.
* **Device access.** `usb_msc_flash_read_block()`, `_write_block()` and
  `_flush()` give the device itself the disk's blocks, through the same
  cache, with the disk ejected from the host. A file system on top is a
  separate library, `lib_pico_fat12`.
* **Contexts.** The protocol runs in the USB interrupt and the medium's
  work in the async context. `usb_msc_sync()`, eject, insert, write
  protect and format are thread context, on either core; the first four
  run their medium work through `async_context_execute_sync()`, so not
  from a worker of the same context.
* **Other media.** `read()` and `write()` run in the USB interrupt and
  move at most a packet; `write()` returns `USB_MSC_IO_BUSY` to hold the
  packet until `task()` has run in the worker. Leave `clean` NULL for a
  write-through medium. With the default context the worker is an
  interrupt too: busy waits are fine, sleeping is not.
* **Size.** 7.9 KB flash on RP2040, 6.9 KB on RP2350, for the driver and
  the flash medium, plus about 3.6 KB for the default context and the SDK
  alarm pool, mutex and semaphore code it brings (less if the application
  already uses them); 4.9 KB RAM, 4 KB of it the sector cache.

The SCSI commands and sense data are listed in [MSC_SCSI.md](MSC_SCSI.md).
`examples/msc_flash` is the disk with a serial console
([EXAMPLES.md](EXAMPLES.md#9-msc_flash)).
