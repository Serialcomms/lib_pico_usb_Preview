# lib_pico_usb

> **This repository is no longer updated.** Development continues in
> [lib_pico_usb_rc1](https://github.com/Serialcomms/lib_pico_usb_rc1).

A small, readable USB device stack for the Raspberry Pi RP2040 and RP2350,
written for the Pico C SDK as a replacement for TinyUSB in C projects.

Beta: USB core, CDC, HID, NCM and mass storage are tested on hardware
against Windows 10, Ubuntu and macOS hosts. Sections below expand on tap.

<details>
<summary><b>Features</b></summary>

* Device mode only, on the chip's own USB controller.
* Fully interrupt driven; nothing to poll from the main loop.
* A reusable core with class drivers on top: CDC/ACM serial, HID,
  CDC/NCM USB Ethernet and mass storage. A composite device is two or
  three `*_init()` calls.
* Optional TCP/IP over the network class: lwIP with a DHCP client, so the
  host's network configures the device, and a dispatch point that lets the
  application claim frames before lwIP sees them. The device never serves
  DHCP ([DESIGN.md](docs/DESIGN.md), "Why a USB device does not serve DHCP").
* Optional USB disk in the board's own flash (`pico_usb_msc_flash`),
  FAT12-formatted on first use, surviving UF2 updates. The companion
  library [lib_pico_fat12](https://github.com/Serialcomms/lib_pico_fat12)
  lets the device's own code create and read files on it.
* Optional telnet console in place of a USB serial port
  (`pico_usb_ncm_telnet`), or an SSH console with password login
  (`pico_usb_ncm_sshd`). Its host key and password hash can be read from
  flash by anyone with the board in hand; the library writes no OTP, so
  production devices need their own secure boot and OTP arrangements
  ([USING.md](docs/USING.md#security-what-a-flash-read-reveals)).
* Lock-free ring buffers, no `malloc` outside mbedTLS (the SSH client and
  server: its bignum arithmetic allocates).
* Pico SDK 2.x (tested with 2.3.1) on `pico`, `pico_w`, `pico2`, `pico2_w`
  and the Pimoroni Pico Plus 2.

</details>

<details>
<summary><b>Status: beta</b></summary>

| Area | Tested on |
|---|---|
| USB core, CDC, HID, raw NCM | Windows 10, Ubuntu (Pimoroni Tiny 2350) |
| DHCP client and NTP (`ncm_ntp`) | Windows 10 ICS, Ubuntu shared mode |
| HTTP server (`ncm_http`) | Windows 10, Ubuntu, macOS (Safari, mDNS) |
| Throughput (`ncm_iperf`) | Ubuntu: 6.6 Mbit/s in, 7.7 Mbit/s out, 68% and 79% of the full-speed USB ceiling |
| Telnet and raw TCP console (`pico_usb_ncm_telnet`) | `ncm_http` on hardware |
| SSH client (`pico_usb_ncm_ssh`) | `ssh_client` on RP2040 and RP2350 against OpenSSH |
| Mass storage and the flash disk (`pico_usb_msc_flash`) | Ubuntu (Pico 2: read, write, eject and reinsert), Windows 10 (eject and reinsert) |
| SSH console server (`pico_usb_ncm_sshd`) | OpenSSH 9.6 and PuTTY `plink` against the server on a PC (`test/sshd`); not yet on hardware |

Not yet tested: Windows 11, bridged rather than shared host networking,
and throughput on hosts other than Ubuntu. Everything is also exercised on
a PC against a simulated controller, and every source compiles
warning-free for both chips.

</details>

<details>
<summary><b>Documentation</b></summary>

| Document | Contents |
|---|---|
| [USING.md](docs/USING.md) | Adding the library, class APIs, lwIP, configuration options, interrupts and cores |
| [EXAMPLES.md](docs/EXAMPLES.md) | The nine examples, `ncm_http` options, throughput results |
| [HOST_SETUP.md](docs/HOST_SETUP.md) | Giving the device the host's network: [Windows](docs/HOST_WINDOWS.md), [Linux](docs/HOST_LINUX.md), [macOS](docs/HOST_MACOS.md) |
| [HOST_SERVER_ACCESS.md](docs/HOST_SERVER_ACCESS.md) | Reaching a server on the device |
| [TESTING.md](docs/TESTING.md) | Syntax check and host test suite |
| [DESIGN.md](docs/DESIGN.md) | How the pieces fit together |
| [NCM_SPEC.md](docs/NCM_SPEC.md) | What CDC-NCM offers, and which parts this uses |
| [MSC_SCSI.md](docs/MSC_SCSI.md) | The SCSI commands mass storage answers, and its sense data |
| [USB_HUBS.md](docs/USB_HUBS.md) | Hub faults that look like device faults, and choosing a hub |
| [GLOSSARY.md](docs/GLOSSARY.md) | Abbreviations |

</details>

<details>
<summary><b>Companion library: files on the flash disk</b></summary>

[lib_pico_fat12](https://github.com/Serialcomms/lib_pico_fat12) is a small
FAT12 library for the device's side of the flash disk: 8.3 names,
subdirectories, and the usual open, read, write, seek, rename, remove and
directory calls. Its USB adapter takes the disk from the host while the
device works on it and gives it back afterwards, so the host never sees a
half-written file. `examples/flash_files` there shows both sides at once:
the board is a USB disk and a serial console, and keeps a boot counter and
log on the disk.

</details>

<details>
<summary><b>Quick start</b></summary>

To try it without building anything, each
[release](../../releases) carries `examples/ncm_http` with the telnet
console and `examples/msc_flash`, prebuilt for the Raspberry Pi Pico and
Pico 2 and the Pimoroni Tiny 2040 and Tiny 2350. Releases are built from
source by `.github/workflows/build.yml` when a `v*` tag is pushed.

Every project needs these CMake lines; each example below adds its own.

```cmake
set(SKIP_TINYUSB 1)                 # before include(pico_sdk_import.cmake)
...
add_subdirectory(path/to/lib_pico_usb)
pico_enable_stdio_usb(my_app 0)     # off: that would pull in TinyUSB
```

<details>
<summary><b>USB serial port</b></summary>

```cmake
target_link_libraries(my_app pico_stdlib pico_usb_cdc)
```

```c
#include <stdio.h>
#include "pico/stdlib.h"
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

</details>

<details>
<summary><b>Telnet console instead of a USB serial port</b></summary>

The device is a USB network adapter only; `printf` and `getchar` go over
telnet.

```cmake
target_link_libraries(my_app pico_stdlib pico_usb_ncm_telnet)
```

```c
#include <stdio.h>
#include "pico/stdlib.h"
#include "pico_usb/usb_device.h"
#include "pico_usb/usb_ncm_lwip.h"
#include "pico_usb/usb_ncm_telnet.h"

static usb_ncm_t net;

int main(void) {
    static const usb_device_config_t config = {
        .vendor_id = 0x2E8A, .product_id = 0x000B, .device_version = 0x0100,
        .manufacturer = "Me", .product = "My device", .max_power_ma = 100,
    };
    static const usb_ncm_lwip_config_t lwip_config = {
        .hostname = "my-pico",
    };

    usb_ncm_init(&net, NULL);
    usb_ncm_lwip_init(&net, &lwip_config);  // DHCP lease from the host
    usb_ncm_telnet_init(NULL);              // listen on port 23
    usb_ncm_telnet_stdio_init();            // printf / getchar over telnet
    usb_device_init(&config);

    uint32_t next_ms = 0;

    while (true) {
        usb_ncm_lwip_poll();                // never block this loop
        usb_ncm_telnet_poll();

        uint32_t now_ms = to_ms_since_boot(get_absolute_time());

        if (usb_ncm_telnet_connected() && now_ms >= next_ms) {
            printf("hello\n");
            next_ms = now_ms + 1000;
        }
    }
}
```

1. Fetch lwIP once: `git -C $PICO_SDK_PATH submodule update --init lib/lwip`.
2. Share the host's network with the new USB adapter
   ([HOST_SETUP.md](docs/HOST_SETUP.md)).
3. Find the device's address in the host's neighbour table (`ip neigh` on
   Linux, `arp -a` on Windows and macOS), or give it an mDNS name as
   `examples/ncm_http` does.
4. `telnet <address>`. Windows 10 needs the optional Telnet Client feature,
   or PuTTY.

Keys go as pressed and are not echoed, as on a serial terminal. Raw TCP for
`nc`, history replay and the contexts each call is safe from are in
[USING.md](docs/USING.md), section 11.

</details>

<details>
<summary><b>SSH client</b></summary>

The device logs in to an SSH server on the host and runs a command.

```cmake
target_link_libraries(my_app pico_stdlib pico_usb_ncm_ssh)
target_compile_definitions(my_app PRIVATE PICO_USB_NCM_LWIP_ADDRESSING=0)
pico_enable_stdio_uart(my_app 1)    # output on the UART; USB is the network
```

```c
#include <stdio.h>
#include "pico/stdlib.h"
#include "pico_usb/usb_device.h"
#include "pico_usb/usb_ncm_lwip.h"
#include "pico_usb/usb_ncm_ssh.h"

static usb_ncm_t net;

static const uint8_t host_key_sha256[32] = { 0 };  // the server's fingerprint

int main(void) {
    static const usb_device_config_t config = {
        .vendor_id = 0x2E8A, .product_id = 0x000C, .device_version = 0x0100,
        .manufacturer = "Me", .product = "My device", .max_power_ma = 100,
    };
    static const usb_ncm_lwip_config_t lwip_config = {
        .address = { 192, 168, 137, 2 },    // static: the host is .1
        .netmask = { 255, 255, 255, 0 },
    };
    static const usb_ncm_ssh_config_t ssh_config = {
        .server_ip = { 192, 168, 137, 1 },
        .user = "pi",
        .password = "secret",               // ssh_client reads it from the console
        .command = "uname -a",              // NULL: interactive shell
        .host_key_sha256 = host_key_sha256,
    };

    stdio_init_all();                       // console on the default UART
    usb_ncm_init(&net, NULL);
    usb_ncm_lwip_init(&net, &lwip_config);
    usb_device_init(&config);

    bool started = false;
    uint8_t buf[128];

    while (true) {
        usb_ncm_lwip_poll();                // never block this loop
        usb_ncm_ssh_poll();

        if (!started && usb_ncm_lwip_link_up()) {
            started = usb_ncm_ssh_connect(&ssh_config);
        }

        uint32_t n = usb_ncm_ssh_read(buf, sizeof buf);
        fwrite(buf, 1, n, stdout);
    }
}
```

1. Fetch lwIP and mbedTLS once:
   `git -C $PICO_SDK_PATH submodule update --init lib/lwip lib/mbedtls`.
2. Give the host's NCM adapter 192.168.137.1/24.
3. On the server, OpenSSH with an ECDSA host key and
   `PasswordAuthentication yes`. Put its fingerprint in `host_key_sha256`:
   `cut -d' ' -f2 /etc/ssh/ssh_host_ecdsa_key.pub | base64 -d | sha256sum`.
   Until it is set the server is refused.

Algorithms, host key checking and the state machine are in
[USING.md](docs/USING.md), section 12; `examples/ssh_client` adds a
password prompt and a shell mode.

</details>

HID, raw Ethernet frames, lwIP and mass storage are in
[USING.md](docs/USING.md).

</details>

<details>
<summary><b>Layout</b></summary>

```
lib_pico_usb/
  include/pico_usb/     public headers; usb_config.h holds the options
  core/                 device core
  cdc/                  CDC/ACM class driver and stdio binding
  hid/                  HID class driver
  ncm/                  CDC/NCM class driver
  msc/                  mass storage class driver and the flash disk
  multicore/            usb_device_init_on_core1()
  lwip/                 lwIP netif glue, DHCP client, lwipopts.h
  telnet/               stdio over TCP: telnet or raw
  ssh/                  SSH-2 client (mbedTLS)
  sshd/                 SSH-2 console server (mbedTLS)
examples/               cdc_serial, hid_joystick, ncm_raw, ncm_ntp, ncm_http, ncm_iperf, ssh_client, ssh_server,
                        msc_flash
test/                   syntax_check.sh and the host test suite
docs/                   see Documentation above
```

</details>

<details>
<summary><b>Chip support</b></summary>

The RP2040 and RP2350 USB controllers share a design and DPRAM layout.
Differences handled:

* `MAIN_CTRL.PHY_ISO` (RP2350 only) is cleared at init.
* RP2040-E2: `ABORT` is used only on B2 silicon and later.
* RP2040-E5: the SDK's B0/B1 enumeration fix is called after bus reset when
  the SDK is built with B0/B1 support.
* RP2040-E15: bulk IN buffers are not armed in the last 200 µs of a frame,
  avoiding a lock-up on Raspberry Pi 4 / 400 hubs. On by default for the
  RP2040; `PICO_USB_RP2040_E15_FIX=1` enables it on the RP2350.
* The 12-cycle gap the SIE needs between the two buffer-control writes that
  arm a buffer.

**RP2350 RISC-V cores** (`-DPICO_PLATFORM=rp2350-riscv`): the library and
examples build warning-free; not yet tested on hardware. The library has
no architecture-specific code. One difference affects `pico_usb_ncm_ssh`:
mbedTLS has assembly for its bignum arithmetic on Arm but not on RISC-V,
where it uses portable C. The key exchange and host key check, which are
bignum work, are therefore slower than on the Arm cores. Data after the
handshake (AES, SHA-256) has no assembly on either, so throughput is
unaffected.

</details>

<details>
<summary><b>Licence</b></summary>

BSD-3-Clause, see [LICENSE](LICENSE). No TinyUSB code is used; the stack is
written from the RP2040 / RP2350 datasheets and the USB, CDC, HID, NCM and
mass storage (BOT, SPC, SBC) specifications.

</details>
