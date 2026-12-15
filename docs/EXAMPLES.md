# Examples

Each example is a Raspberry Pi Pico VS Code extension project: open the
example's own folder (not the repository root), pick the board, build. From
the command line:

```sh
cd examples/cdc_serial
cmake -B build -DPICO_BOARD=pico2   # or pico, pico_w, pimoroni_pico_plus2_rp2350 ...
cmake --build build
```

The link prints flash and RAM use. The network examples need the host set
up first: [HOST_SETUP.md](HOST_SETUP.md).

Contents:

1. [cdc_serial](#1-cdc_serial)
2. [hid_joystick](#2-hid_joystick)
3. [ncm_raw](#3-ncm_raw)
4. [ncm_ntp](#4-ncm_ntp)
5. [ncm_http](#5-ncm_http)
6. [ncm_iperf](#6-ncm_iperf)
7. [ssh_client](#7-ssh_client)
8. [ssh_server](#8-ssh_server)
9. [msc_flash](#9-msc_flash)

---

## 1. cdc_serial

A COM port / `ttyACM` / `cu.usbmodem` that echoes input and prints a status
line every five seconds. Press Esc, then `s` statistics, `c` line coding,
`l` LED, `d` / `r` toggle DCD / DSR, or `b` reboot to BOOTSEL. Keys only
act when typed singly, so pasted text never triggers them.
`-DCDC_BOOTSEL_ON_1200_BAUD=1` adds the 1200-baud BOOTSEL reset, so
`picotool load -f` needs no button. `-DUSB_CONNECT_DELAY_MS=N` (also in
`ncm_http`) waits N ms before connecting to the bus, standing in for slow
application setup.

## 2. hid_joystick

A 4-axis, 16-button joystick that drives itself: the stick traces a circle
and the buttons press in turn.

## 3. ncm_raw

A USB Ethernet adapter that answers ARP and ping by hand, with no TCP/IP
stack: `ping 192.168.7.1`. A CDC console shows counters. The host needs a
static address; the header comment has the commands for each OS. This is
the example for debugging the frame layer.

## 4. ncm_ntp

The device takes a DHCP lease from the host's shared or bridged network,
resolves an NTP server by name or takes one from DHCP option 42, and sets
the always-on timer from the reply. The clock survives a warm reset, so a
board told the time once still reports it if the network fails later.

## 5. ncm_http

`ncm_ntp` plus a web server on TCP 80. One self-refreshing page shows the
clock and its source, board ID, MAC, chip and versions, the lease, frame
and HTTP counters, lwIP heap and on-chip temperature. It loads nothing
external (no CDN, script or favicon), since the device behind NAT cannot
reach one.

The page is at `http://rp2350.local/` (or `rp2040.local`) through mDNS, or
at the device's IP address shown on the console. Only the host can reach it
under NAT; [HOST_SERVER_ACCESS.md](HOST_SERVER_ACCESS.md) covers reaching
it from elsewhere.

It uses lwIP's raw TCP API rather than `pico_lwip_http`, whose static
filesystem suits nothing here. The HTTP logic is in `http_server.c` with no
lwIP in it, so the host tests can call it.

Configure-time options:

| Option | Default | Purpose |
| --- | --- | --- |
| `HTTP_PORT` | 80 | TCP port |
| `HTTP_REFRESH_SECONDS` | 5 | Page auto-refresh; 0 turns it off |
| `HTTP_MAX_CONNECTIONS` | 3 | Connection slots; a browser opens two or three, each costs a page buffer |
| `HTTP_BODY_MAX` | 3584 | Page buffer per slot; the page is about 2.2 KB |
| `HTTP_WRITE_CHUNK_MAX` | `TCP_MSS` | Cap on one `tcp_write`; set small to exercise split writes |
| `HTTP_TEMPERATURE` | 1 | Show the on-chip temperature; 0 leaves out the ADC |
| `HTTP_MDNS_NAME` | `rp2040` / `rp2350` | mDNS name, one label without `.local`; empty leaves mDNS out |
| `HTTP_CONSOLE` | `usb` | `telnet`: console on TCP port 23 instead of a USB serial port; `tcp`: the same, raw, for `nc`; `ssh`: SSH on port 22, needs `SSH_PASSWORD` |
| `SSH_USER`, `SSH_PASSWORD` | `pico`, none | `HTTP_CONSOLE=ssh` login; only the password's SHA-256 is built in |

Example: `cmake -B build -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1`.

## 6. ncm_iperf

`ncm_ntp`'s network half with lwIP's `lwiperf`: a listener on TCP 5001,
and a keypress that runs a test towards the lease's gateway (the host,
under ICS or NAT). `IPERF_CONSOLE` selects `usb` (default), `uart` or
`none`.

* It speaks **iPerf 2, not iperf3**. Install `iperf`.
* Full-speed USB carries at most 19 × 64-byte bulk transactions per 1 ms
  frame: **9728 kbit/s is the ceiling**, and 6 to 9 Mbit/s is the link
  working properly. The result line gives the percentage of that ceiling.

It is the only example that overrides the library's lwIP settings: the
default 2 × MSS window caps throughput at about 4.4 Mbit/s on the measured
5.35 ms round trip. `iperf_lwipopts.h` explains, and says what not to copy:
the tuning suits one saturating stream, and `LWIP_DHCP_GET_NTP_SRV 0` would
break `ncm_ntp`. The NCM block sizes in `usb_config.h` do generalise.

### Results

Measured on Ubuntu, RP2350, every TCP segment full, nothing retransmitted
or dropped: best of the sweep **6568 kbit/s host to device (68% of the
ceiling) and 7656 device to host (79%)**; repeat runs gave 6496 and 7712,
within 0.4%. Transmit beats receive because the transmit path is this
library's code, while receive takes what the host's `cdc_ncm` driver sends.

* **TCP window:** saturates at 8 × MSS. Halving to the library's 2 × MSS
  costs 33% inbound.
* **TX queue:** the 2048 default holds one frame, which prevents
  aggregation on transmit and costs 5.7% outbound.
* **NTB IN:** 8192 gains 3.4% outbound. NTB size does not help receive.
* **NTB OUT:** knee at 4096; the 2048 default costs 3.5% inbound, because
  Linux puts two datagrams in a 4096 block and declines a third.
* **Measured optimum:** `NTB_IN 8192 / NTB_OUT 4096 / TX_QUEUE 8192`.
* **CPU:** interrupt core placement changes nothing; an RP2040 at 200 MHz
  instead of 125 gains 2 to 4%. An RP2350 at 150 MHz beats an RP2040 at
  200 MHz by 11.3% outbound.
* **CDC console:** costs about 11% inbound against a no-console build.
* **RP2040-E15 workaround:** costs nothing measurable. Tiny 2040 at
  125 MHz, on and off: 6832 kbit/s out both times, 6544 and 6528 in.

Software levers are exhausted; the rest is USB frame timing and host
scheduling. Hosts other than Ubuntu are untested.

Example: `cmake -B build -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1`.

## 7. ssh_client

Connects to an SSH server on the host and prints the output of
`seq 1 5000; echo END-OF-OUTPUT`, or with `-DSSH_SHELL=ON` opens a shell
and forwards console keys to it. The console is UART1 (GP4 TX, GP5 RX),
so USB carries only the network link. The password is typed on the
console at boot, without echo; it is not in the firmware.

* **Addressing.** Static: the device is 192.168.137.2, the host
  192.168.137.1, set by hand on the host's NCM adapter. No DHCP or ICS.
* **Before building.** Set `SSH_USER` and `ssh_host_key_sha256` in
  `main.c`. The fingerprint is all zeros until then, so the server is
  refused. [USING.md](USING.md#12-ssh-client) has the command that prints
  it.
* **Server.** OpenSSH with an ECDSA host key and password logins, listening
  on 192.168.137.1:22. Under WSL that means a port forward from the
  Windows address to WSL and a firewall rule for it.
* **One connection per boot.** After a close or failure, reset the board.

Tested on RP2040 and RP2350 against OpenSSH: exec, a 5000-line command,
wrong password refused, and an interactive shell.

## 8. ssh_server

The device as a USB network adapter with an SSH console and nothing else:
DHCP from the host, mDNS for the name, and `pico_usb_ncm_sshd` for the
session ([USING.md](USING.md#13-ssh-console-server)). No HTTP server and no
serial port.

```sh
cd examples/ssh_server
cmake -B build -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1 -DSSH_PASSWORD=...
cmake --build build
ssh pico@rp2350.local
```

The host key and the password's SHA-256 can be read from the board's
flash, and the plaintext password stays in `build/CMakeCache.txt`
([USING.md](USING.md#security-what-a-flash-read-reveals)). Fine on a desk;
a production device needs secure boot and OTP.

After login the banner gives the firmware version, the board's unique id
and the SSH session's details; single keys show more:

| Key | Shows or does |
|---|---|
| `b` | Board: chip and revision, core, clock, flash and RAM use, main stack, die temperature, uptime, last reset, firmware and SDK versions |
| `n` | Network: link, device MAC, address, netmask, gateway, DNS, lease age, hostname, mDNS name, frame counters |
| `s` | SSH: login, host key fingerprint, key exchange and its time, cipher and MAC, session length, counters |
| `u` | USB: configured state and address, interrupt core, controller counters |
| `r`, `B` | Reboot, or reboot into BOOTSEL; the host sees the link go down first |
| `q` | Log out from the device side; the client exits with status 0 |
| `h` | Help |

* **First boot.** Creates the host key and stores it in flash. Compare the
  fingerprint the client shows on first connection with `s`.
* **LED.** Dark without a link, blinking while waiting for an address,
  steady once addressed, with a short dark pulse each second while someone
  is logged in.
* **mDNS.** `_ssh._tcp` is advertised too, so a Bonjour browser lists the
  device. A name already taken on the network becomes the name with the
  last four digits of the board id.

Configure-time options:

| Option | Default | Purpose |
| --- | --- | --- |
| `SSH_PASSWORD` | none | Required; only its SHA-256 is built in |
| `SSH_USER` | `pico` | Login name |
| `MDNS_NAME` | `rp2040` / `rp2350` | mDNS name, one label without `.local`; empty leaves mDNS out |
| `UF2_VERSION` | `V01` | Suffix of the `.uf2` copy, also shown on the banner |
| `DEVICE_VERSION` | `0x0100` | USB `bcdDevice`; bump to get past a failure Windows has cached |

Size: 181 KB of flash and 93 KB of RAM on RP2040, 166 KB and 94 KB on
RP2350.

## 9. msc_flash

A USB disk in the board's own flash, with a CDC serial console:
`pico_usb_msc_flash` ([USING.md](USING.md#14-mass-storage)). The first boot
finds the disk blank and formats it FAT12, labelled with the chip
(`RP2040-DISK` or `RP2350-DISK`); after that it keeps its files across
reboots and UF2 updates.

```sh
cd examples/msc_flash
cmake -B build -DPICO_BOARD=pimoroni_tiny2350 -DPICO_DEFAULT_LED_PIN_INVERTED=1
cmake --build build
```

Opening the serial port shows the disk's state; single keys show more:

| Key | Shows or does |
|---|---|
| `d` | Disk: state, flash range, size, idle write-back time, command, block and flash counters |
| `b` | Board: chip, clock, flash map (program, free, disk, reserved), static RAM, firmware |
| `u` | USB: configured state and address, controller counters |
| `s` | Write back the cache now |
| `e`, `i` | Eject the disk from the host's view, and insert it again |
| `w` | Write-protect the disk, or allow writes again; the host is told |
| `F` | Format: asks for `y`, ejects, writes an empty FAT12, inserts |
| `r`, `B` | Reboot, or reboot into BOOTSEL; the command in progress finishes and the cache is written back first |
| `h` | Help |

* **LED.** On while the disk is present, off for a moment on each
  transfer.
* **Main loop.** Only the console: the flash work runs in the mass storage
  driver's async context, in a low-priority interrupt.
* **Unmount first.** Eject on the host before `e`, `w` or `F`; the device
  cannot tell whether the host has it mounted.
* **Host eject notice.** The console prints a line when the host ejects
  the disk (START STOP UNIT), and again when it is back.
* **Write speed.** Each new 4 KB sector written costs an erase, about
  45 ms: expect tens of KB/s writing, several hundred KB/s reading.

Configure-time options:

| Option | Default | Purpose |
| --- | --- | --- |
| `MSC_FLASH_SIZE` | `524288` | Disk size in bytes, a multiple of 4096; changing it moves the disk |
| `MSC_FLASH_READ_ONLY` | `OFF` | Start with the disk write-protected |
| `UF2_VERSION` | `V01` | Suffix of the `.uf2` copy, also shown on the banner |
| `DEVICE_VERSION` | `0x0100` | USB `bcdDevice`; bump to get past a failure Windows has cached |

Size: 48 KB of flash and 15 KB of RAM on RP2040, 43 KB and 16 KB on
RP2350.
