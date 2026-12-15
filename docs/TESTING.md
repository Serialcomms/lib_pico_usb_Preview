# Testing

Three checks run without a board, from the repository root:

```sh
test/syntax_check.sh ~/pico-sdk     # clang, Cortex-M0+ and Cortex-M33, -Wall -Wextra
test/host/run.sh ~/pico-sdk         # PC build with a simulated controller
sudo test/sshd/run.sh ~/pico-sdk    # the SSH server against real SSH clients
```

`syntax_check.sh` and `host/run.sh` include the lwIP layer when the SDK's
lwIP submodule is fetched, and skip it with a note otherwise; `sshd/run.sh`
needs lwIP and mbedTLS.

The host tests use the default compile-time options, except
`PICO_USB_MSC_RECONNECT_MS=1000`, and run once per addressing mode (static,
DHCP client); test other non-default configurations separately:

```sh
CC='cc -DPICO_USB_NCM_NTB_IN_SIZE=4096 -DPICO_USB_NCM_NTB_OUT_SIZE=4096' \
    test/host/run.sh ~/pico-sdk
```

On a board, rule out the USB hub first: see [USB_HUBS.md](USB_HUBS.md).

## Syntax check

`syntax_check.sh` compiles every library and example source for both
chips, and fails on `memcpy()` into USB DPRAM. It once caught a `%` in a
CSS string passed as a `printf` format in `ncm_http`, which gcc built
silently.

## Host tests

`test/host/test_main.c` builds the core and class drivers with the system
compiler against a model of the controller's registers and DPRAM, then acts
as the host.

* **Core, CDC, HID:** bus reset; every standard request Windows, macOS and
  Linux send during enumeration; string descriptors and zero-length-packet
  edge cases; STALL of unsupported requests; endpoint halt; HID GET/SET_REPORT
  and IDLE; CDC line coding, control lines, break and SERIAL_STATE; bulk
  transfer through both buffers with data toggle checks; receive flow
  control; zero-length OUT; Microsoft OS descriptors; suspend/resume, a
  bus reset ending a suspend, remote wakeup and its 5 ms rule; CLEAR_FEATURE
  on an endpoint that was not halted; CDC not connected while suspended;
  a CDC receive buffer smaller than a packet; disconnect before init;
  re-enumeration.
* **NCM:** alone and composite with CDC and HID; `GET_NTB_PARAMETERS`;
  alternate settings; NTB transmit of one frame, several aggregated, an
  exact-MTU frame and an exact multiple of 64 bytes; NTB receive of valid
  blocks and about thirty malformed ones; flow control with nothing lost;
  bus reset and suspend/resume during traffic.
* **Packet filter:** nothing filtered until `SET_ETHERNET_PACKET_FILTER`,
  each of the five bits honoured, filter forgotten on reconfiguration.
* **lwIP layer:** netif MTU, address and link state (link changes reach
  lwIP only from the poll function); `claim_frame` dispatch both ways; a
  claim-everything build with no netif; ARP and ping end to end with
  checksums; the DHCP client against a fake server, including option 42,
  restarting discovery, and restarting with the link.
* **Telnet console:** the input ring, the IAC filter and option
  negotiation (RFC 1143, including a DONT refusing the device's offer).
* **Mass storage:** enumeration and GET_MAX_LUN; INQUIRY (with the
  allocation length and the serial number page), READ CAPACITY, READ
  FORMAT CAPACITIES, MODE SENSE(6) and (10); READ and WRITE round trips;
  the thirteen cases of BOT 6.7, each through to its CSW and residue; an
  invalid CBW held halted through CLEAR_FEATURE until the class reset;
  unknown command, LBA out of range, wrong LUN, read error part-way
  through, write protect; a medium that holds packets busy; UNIT
  ATTENTION on insertion, once; host and application eject, PREVENT
  ALLOW; write protect switched at run time, reported once per change.
* **Mass storage, orderly disconnect** (the host played during the wait):
  a WRITE in progress finishes and lands in flash before the reboot; new
  commands are refused NOT READY; a host that stops mid-command delays it
  to the timeout, with an earlier write already in flash at the first
  millisecond; the disk works after reconnecting.
* **Mass storage, after a host power-off** (START STOP UNIT, then a
  suspend that does not end): the pull-up drops after the wait, the disk
  is put back, the pull-up returns after the gap and the device
  enumerates; nothing happens for a suspend with no stop before it, one
  too long after the stop, or one the host resumes from.
* **Async context** (a poll-style context on simulated time,
  `async_context_fake.c`, behind a stub of the SDK header): the USB
  interrupt marks the worker pending; idle write-back on the timer, also
  with the bus suspended, and after a write to a sector already written
  back; a context passed in is used and the default left alone; init fails
  without one.
* **Flash disk** (on RAM with NOR rules, `msc_flash_fake.c`): FAT12 format
  of a blank disk and not of a used one; refusal of a disk over the
  program; write-back skipped when unchanged, programmed without erase,
  erased otherwise; reads served from the cache; switching sectors; idle
  write-back; FUA; a program failure and a refused lockout reported by
  SYNCHRONIZE CACHE, the refused lockout keeping the data for the next
  try; write-back before an orderly reboot; format after
  eject; no erase or program outside the lockout.
* **ncm_http's `http_server.c`:** requests split at every byte; bare LF and
  CRLF; query strings; 404, `HEAD` and 405; over-long paths rejected rather
  than truncated; a client that never finishes its headers; responses
  handed out in pieces across the header/body seam; refused writes; page
  truncation; finite connection slots returned when a client vanishes.

Not covered, since the simulator has no TCP peer: `ncm_http`'s lwIP
callbacks in `main.c`, the telnet TCP side (`usb_ncm_telnet.c`) and the
SSH client (`usb_ncm_ssh.c`); all three are covered on hardware. The SSH
server has its own test, below. Also not covered: the RP2040-E15 workaround (the
harness builds without `PICO_RP2040`) and the double-buffered OUT resync
(the simulated controller always fills buffers in turn). On hardware,
`out_buffer_resyncs` in `usb_device_get_stats()` should stay 0.

Everything runs clean under AddressSanitizer and UBSan, which is the real
check behind the malformed-block, malformed-DHCP and truncation cases.

The mass storage and flash disk tests were checked the same way: thirty-eight
faults, from a halt that discards queued data to a sector switch that
drops the cache, each caught (one by AddressSanitizer rather than a
check). The FAT12 layout was also checked outside the suite: images
formatted at 64 KB, 512 KB, 1, 4 and 8 MB pass `fsck.fat -n`, and mtools
copies a file onto each.

Every HTTP server test has been seen to fail: faults were introduced into
`http_server.c` one at a time and the suite run against each. That found
three tests that passed against broken code and one that crashed the suite.
A test never seen to fail is not evidence.

## SSH server against real clients

`test/sshd/run.sh` builds the server's sources, lwIP and mbedTLS for the
PC, with the library's own `lwipopts.h` and `mbedtls_config.h`, and runs
them on a Linux TAP interface (192.168.77.2) in place of the USB link; a
file stands in for the key's flash sector. OpenSSH's `ssh`, and PuTTY's
`plink` when installed, then log in for real. Needs root (the TAP
interface), `expect` and `sshpass`.

It checks: the host key created on first start and the same key loaded
after a restart, with `StrictHostKeyChecking=yes`; the fingerprint the
client records against the server's own; password login and echo; 400
lines of output through the 4 KB ring and the client's window; 3000 bytes
of input through the 256-byte window; the `@libssh.org` key exchange name
and strict KEX; three wrong passwords disconnecting, each delayed; a
second connection refused while one is open; a silent client dropped at
the login grace time; a logout from the device side ending with exit
status 0; no protocol errors; AddressSanitizer and UBSan clean.
The run uses shorter limits than the defaults (5 s grace, 0.5 s per
failure).

Not covered there: the flash storage (`sshd_storage_flash.c`), the stdio
binding, the console lock between cores, and the time the elliptic-curve
operations take on the chips.
