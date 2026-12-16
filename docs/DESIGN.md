# lib_pico_usb design notes

## Goals

* Readable: small files, small functions, one job each. Someone who knows
  USB should be able to follow a request from the interrupt to the reply.
* Interrupt driven throughout. There is no `tud_task()`.
* One core, many classes. Adding a class means writing one file against
  `usb_class.h`, `usb_endpoint.h` and `usb_control.h`; the core never has
  to change.
* RP2040 and RP2350 from the same sources, device mode only.

## Layers

```
 application        main.c: usb_cdc_init(), usb_hid_init(), usb_ncm_init(),
                    usb_device_init()
 ------------------------------------------------------------------------
 optional, on NCM   lwip/usb_ncm_lwip.c         netif glue, frame dispatch
                                                (target pico_usb_ncm_lwip)
                    telnet/usb_ncm_telnet*.c    stdio over TCP
                                                (target pico_usb_ncm_telnet)
 ------------------------------------------------------------------------
 class drivers      cdc/usb_cdc.c  hid/usb_hid.c  ncm/usb_ncm.c   (usb_class.h)
 ------------------------------------------------------------------------
 core               usb_device.c      state machine, IRQ dispatch, class registry
                    usb_requests.c    Chapter 9 standard requests, routing to classes
                    usb_control.c     endpoint 0 transfer state machine
                    usb_descriptors.c device / configuration / string descriptors
                    usb_endpoint.c    endpoints 1-15: DPRAM, buffer control, double buffering
                    usb_hw.c          controller reset, muxing, pull-up, interrupt enables
                    usb_ring_buffer.c SPSC ring buffer used by the classes
                    usb_ms_os.c       Microsoft OS descriptors, so Windows binds its NCM driver
                    usb_reboot.c      orderly disconnect, wait, then reboot
 ------------------------------------------------------------------------
 hardware           usb_hw (registers) and usb_dpram (4 KB dual-port RAM)
```

`usb_platform.h` is the one place that touches SDK headers for timing,
barriers and critical sections, so the same core compiles on a PC for the
tests with `test/host/usb_host_mock.c` standing in for the silicon.

## Start-up

1. Each class instance registers itself with `usb_class_register()`
   (called from `usb_cdc_init()` / `usb_hid_init()`).
2. `usb_device_init()` builds the descriptors. It walks the class list in
   registration order and asks each instance to write its part of the
   configuration descriptor. While doing that the instance claims
   interface numbers (handed to it), endpoint numbers
   (`usb_endpoint_allocate_number()`) and string indices
   (`usb_descriptor_add_string()`). The core records which class owns
   which interface so that requests can be routed later.
3. If any class emitted an interface association descriptor (CDC and NCM
   both always do) the device descriptor announces the "multi-interface
   function" class `EF/02/01`, which is what makes Windows honour the
   IADs. Not optional in practice, whatever the 1.0 specification says:
   the February 2026 NCM errata makes the IAD mandatory for a 1.1 function
   and gives the reason as hosts expecting it and not working properly
   without it. See `NCM_SPEC.md` §7.2 before removing one to save bytes.
4. The controller is reset, muxed to the PHY, VBUS detect is forced (the
   Pico boards have no VBUS sense wired to the controller), interrupts are
   enabled and the pull-up is switched on.

## Interrupt handler

`usb_device_irq_handler()` reads `INTS` once and handles, in order: buffer
completions, SETUP packets, bus reset, suspend, resume, SOF and error
counters. It finishes by running any work handed over from thread context
(see below). Each handled source has its own W1C clear so nothing is lost
if a new event lands while the handler runs.

## Endpoint 0

`usb_control.c` is a five-state machine: idle, data IN, data OUT, status
IN, status OUT. On SETUP it aborts anything in progress (using the ABORT
register where the silicon supports it), resets the data toggle to DATA1
and dispatches:

* standard requests to `usb_requests.c`;
* class and vendor requests, and standard requests with an interface or
  endpoint recipient, to the owning class driver first, then to the core's
  defaults (GET_STATUS, GET/SET_INTERFACE, endpoint halt).

A handler replies with exactly one of `usb_control_send()`,
`usb_control_receive()` or `usb_control_ack()`; anything else, including a
handler returning `false`, STALLs both directions of endpoint 0. The
hardware clears the stall on the next SETUP.

The data stage runs the way the SETUP packet said, so a reply that does not
fit it is stalled instead of arming the wrong endpoint 0 buffer:
`usb_control_send()` for a host-to-device request with a length,
`usb_control_receive()` for a device-to-host one, `usb_control_ack()` for
any request with a length. The standard requests with no data stage
(CLEAR_FEATURE, SET_FEATURE, SET_ADDRESS, SET_CONFIGURATION, SET_INTERFACE)
are refused with a non-zero `wLength` before they are acted on, as is any
standard request that announces data from the host. The classes do the
same for their own: NCM for SET_ETHERNET_PACKET_FILTER and SET_NTB_FORMAT,
CDC for SET_CONTROL_LINE_STATE and SEND_BREAK, HID for SET_IDLE and
SET_PROTOCOL, mass storage for its reset. HID GET_REPORT sent
host-to-device with a length does not reach the application's callback.

`usb_control_send()` clamps the reply to `wLength`, splits it into 64 byte
packets, and appends a zero-length packet when the reply is shorter than
`wLength` and a multiple of 64 bytes.

`SET_ADDRESS`, and a reboot asked for with
`usb_device_reboot_after_status()`, take effect only once the host has its
answer. Their status packet is armed with `LAST_BUFF`, so the SIE raises
`TRANS_COMPLETE` as it goes and the follow-up runs from that interrupt. No
other packet is marked, so ordinary status stages carry no check for it. A
status IN requested from inside a handler is armed when the handler
returns, since the handler may ask for the reboot after acknowledging and a
buffer cannot be changed once armed. A new SETUP before the status stage
completes cancels a pending address (USB 2.0 section 9.4.6).

The interrupt handler tests one mask on the per-packet path, then
`BUFF_STATUS`. Everything else (bus reset, `TRANS_COMPLETE`, SETUP,
suspend, resume, SOF, error counters) is handled out of line, in this
order: a bus reset first, discarding buffer completions from before it,
so that a reset and the host's next SETUP pending together do not have
the reset wipe the reply; then buffer completions; then `TRANS_COMPLETE`,
so a new address is in place before the next SETUP; then SETUP and the
rest.

## Endpoints 1 to 15

Each endpoint owns one (interrupt) or two (bulk) 64 byte hardware
buffers in DPRAM, allocated when the class opens the endpoint in its
`configured(true)` callback and released again on bus reset or
`SET_CONFIGURATION(0)`.

The controller uses the two buffers strictly alternately and the driver
mirrors that with `next_buffer`. Each buffer's 16-bit control word is
written on its own (halfword access), so one buffer can be re-armed while
the other is in flight without a read-modify-write race against the
hardware's own updates. Arming is the two-step write the datasheet asks
for: control word without AVAILABLE, 12 cycles, control word with
AVAILABLE. The first buffer armed after an endpoint goes idle carries
RESET_BUF_SELECT so the controller starts from buffer 0 again.

Data is copied to and from the DPRAM a byte at a time
(`usb_dpram_write()` / `usb_dpram_read()` in `usb_internal.h`), never with
`memcpy()`: newlib's Cortex-M33 `memcpy()` finishes odd lengths with
unaligned halfword accesses, which fault on device memory, and OUT packets
are copied into RAM before a class driver sees them.

Interrupts are raised per buffer. On completion the driver retires every
finished buffer in order:

* **IN**: the owner's `in_ready()` is called and may queue more packets
  with `usb_endpoint_write()`.
* **OUT**: each packet is offered to the owner's `out_packet()` straight
  from DPRAM. If the owner returns `false` (nowhere to put it) the packet
  stays in its buffer, the host is NAKed, and delivery resumes from that
  packet when the owner calls `usb_endpoint_out_resume()`. That is how the
  CDC receive ring exerts flow control without dropping bytes.

Device OUT endpoints are double buffered too. TinyUSB leaves them single
buffered because a short packet in buffer 0 can leave buffer 1 holding the
start of the *next transfer*; that matters for transfer-oriented classes
but not for a byte stream, and the per-buffer delivery above keeps the
order right.

## Thread context and the second core

Everything in the core runs in the USB interrupt except two small
hand-over functions. Thread code (on either core) never touches endpoint
state directly:

* `usb_endpoint_request_service(ep)` sets a flag and forces the USB
  interrupt (`INTF.BUFF_STATUS`); the handler calls the owner's
  `in_ready()`. `usb_cdc_write()` and `usb_hid_send_report()` use this.
* `usb_endpoint_out_resume(ep)` does the same for a held OUT packet;
  `usb_cdc_read()` uses it when the ring has room again.

The ring buffers are single-producer / single-consumer with free-running
indices and a DMB between data and index updates, so the application side
and the interrupt side can be on different cores. Where a ring has more
than one producer (CDC transmit: `printf` and an echo from the interrupt),
or the interrupt clears a ring the application reads (a new configuration
or data session), the class driver holds `usb_lock_enter()` around the copy:
interrupts masked and a hardware spin lock against the other core. It is
never held across a callback.

The interrupt runs on whichever core called `usb_device_init()`
(`usb_device_get_irq_core()`). Two more things make either core work:

* `usb_device_disconnect()` from the other core cannot mask the interrupt,
  so it sets a request flag, forces the interrupt and waits; the handler
  disconnects. If the handler has not run within 100 ms, the caller drops
  the pull-up itself. On the interrupt's own core it disconnects directly
  with interrupts masked. Before `usb_device_init()` it does nothing.
* `usb_device_remote_wakeup()` is handed to the interrupt the same way. The
  handler signals resume and ends the suspend itself, without waiting for
  a resume interrupt the controller may not raise for a resume the device
  started. It refuses within 5 ms of the suspend (USB 2.0 §7.1.7.7).
* The handler finishes with `__sev()`, because an interrupt on one core
  does not wake the other core from `__wfe()`.

`usb_device_init_on_core1()` (`multicore/usb_multicore.c`, optional target
`pico_usb_multicore`) launches core 1 to call `usb_device_init()` and then
`__wfi()` forever. The low-level `usb_endpoint_write()` remains for the
interrupt core only (class `in_ready()` callbacks); class drivers hand work
over with the two functions above.

## CDC/ACM

Two interfaces (communication with a 16 byte interrupt IN endpoint, data
with 64 byte bulk IN and OUT), four functional descriptors, an IAD.
Supported class requests: SET/GET_LINE_CODING (any baud rate, validated
format), SET_CONTROL_LINE_STATE (DTR/RTS, with the 1200 baud BOOTSEL
convention when enabled, off by default), SEND_BREAK. SERIAL_STATE notifications carry
DCD/DSR/RING etc. to the host and coalesce if sent faster than the host
polls.

Transmit: `usb_cdc_write()` copies into the ring and requests service; the
interrupt fills the two hardware buffers from the ring. Receive: the
interrupt copies each packet into the ring if the whole packet fits,
otherwise holds it. The stdio binding drops output while DTR is low, so a
`printf()` with no terminal attached does not stall.

## HID

One interface, an interrupt IN endpoint and optionally an interrupt OUT
endpoint for output reports. GET_DESCRIPTOR(HID / report) via the
interface, GET/SET_REPORT, GET/SET_IDLE, GET/SET_PROTOCOL (boot devices
only). `usb_hid_send_report()` parks the report in a per-instance slot and
requests service; the interrupt loads it into the endpoint. Periodic
re-sending for a non-zero idle rate is left to the application, as other
stacks do.

## CDC/NCM

Two interfaces again, but unlike CDC they are not symmetrical. The
communication interface (02h / 0Dh / 00h) carries a 16 byte interrupt IN
endpoint for link notifications and lasts as long as the configuration.
The data interface (0Ah / 00h / 01h) has two alternate settings: setting 0
with no endpoints at all, and setting 1 with the 64 byte bulk pair. A host
not using the network leaves it on setting 0, so the device's bulk
endpoints cost the bus nothing (CDC 1.2 section 3.4.1).

That makes NCM the one class here with more than one alternate setting, and
it is handled entirely in the class driver: `control_request()` intercepts
`SET_INTERFACE` and `GET_INTERFACE` on the data interface and opens or
closes the bulk endpoints, which is why `usb_requests.c` still says only
setting 0 exists. Four functional descriptors go with it - Header, Union,
Ethernet Networking (carrying `iMACAddress`) and NCM - and an interface
association groups the pair into one function.

### NTB framing

A full-speed bulk endpoint moves 64 bytes per packet, so one Ethernet frame
per USB transfer would spend most of the bus on per-transfer overhead. NCM
therefore packs several frames into one *network transfer block*: a 12 byte
header (NTH16), one or more datagram pointer tables (NDP16), and the frames,
all located by explicit byte offsets (NCM 1.0 section 3.2). Only the 16-bit
format is implemented; NTB-32 buys nothing on blocks a couple of kilobytes
long, and `SET_NTB_FORMAT(NTB-32)` stalls as the specification intends.

Transmitting, `usb_ncm_write_frame()` copies the frame into a ring buffer
with a tagged two byte length in front of it and requests service; the
interrupt
packs as many queued frames as will fit into one block and streams it out 64
bytes at a time. This is the CDC transmit path with a framing step added,
and it is a ring buffer for the same reason: the interrupt can aggregate
whatever has arrived while the endpoint was busy. The interrupt clears the
queue for a new data session; the write and the clear hold the same lock, so
the clear cannot land between a frame's length and its body. The tag on the
length is a second check: a length word without it makes the interrupt drop
the queue rather than read a frame body as a length. A block whose
length is an exact multiple of 64 is followed by a zero-length packet,
without which the host waits for more of a transfer that has already
finished.

Both directions unwind cleanly if the host halts an endpoint, which empties
its buffers and restarts it at DATA0: the class driver is told through the
endpoint handler's optional `halted` callback and abandons the part-finished
block, rather than sending the tail of an NTB whose header the host never
saw. CDC and HID have nothing to unwind and leave the callback NULL.

Receiving, packets are assembled into one NTB buffer and parsed in place -
there is no second copy, and `usb_ncm_read_frame()` copies straight out of
the block. The descriptors of the frames found in it go to the application
through a ring buffer of their own, for the same reason the CDC data path
uses one: each side advances only its own index and the barriers live inside
the ring, which is what makes the hand-over right with the application on
the other core. While any of those frames is still unread, `out_packet()`
returns `false`, so the host is NAKed rather than the frames being dropped.
An application that would rather be pushed to than poll sets the
`frame_received` callback instead, and the block is released as soon as the
interrupt has handed every frame over.

Between the two is `frames_available`: the frames stay queued, and the
interrupt reports once per block that there is something to read. A reader
in an async context marks its worker pending from it and needs no polling
loop; `lib_pico_ipv4` is driven this way.

Everything in a received block is host-supplied and is treated as hostile.
Before any datagram is handed up, the driver checks the NTH signature and
header length, that `wBlockLength` is not longer than the bytes that
arrived, that each pointer table lies inside the block and is a whole
number of entries long, that each datagram starts past the header and ends
inside the block, that no datagram is empty or longer than the MTU, and
that there are no more datagrams than `wNtbOutMaxDatagrams` promised. The
chain of pointer tables must move strictly forwards, which makes a loop
impossible, and a hard iteration limit backs that up; either check alone
rejects a loop. All the offset arithmetic is 32-bit, so a pair of 16-bit
fields cannot wrap into a value that passes a bounds check. A block failing
any of this is counted in `usb_ncm_blocks_rejected()` and dropped whole,
and the driver resynchronises on the packet that ends the transfer. The
host-side tests cover each case; the sanitizers they are built with are
what would catch a check that is not there.

#### The divisors and alignments, and why they are 4 and not 1

`GET_NTB_PARAMETERS` reports `USB_NCM_ALIGNMENT`, which is 4, for
`wNdpInDivisor`, `wNdpInAlignment`, `wNdpOutDivisor` and `wNdpOutAlignment`.
The specification permits 1, and 1 would work on every host this library
has been tested against. It is deliberately not used, and the reason is
worth recording rather than rediscovering.

In September 2026 the Windows update KB5124008 switched on a previously
feature-flag-gated validation in Microsoft's inbox `usbncm.sys` requiring
`wNdbOutDivisor` - and by symmetry `wNdbInDivisor` - to be at least 4, a
power of 2, and no larger than `dwNtbOutMaxSize`. TinyUSB hardcoded both to
1, so every CFG_TUD_NCM project inherited the same value, and NCM devices
that had worked for years began failing on Windows 11 with Code 10,
`STATUS_DEVICE_HARDWARE_ERROR`, the morning that update installed. It was
root-caused with WinDbg kernel debugging against Microsoft's published host
driver source and fixed by changing 1 to 4:

* `hathach/tinyusb` issue 3913, fixed by pull request 3914
* `raspberrypi/pico-sdk` issue 3305, asking for the submodule bump
* `earlephilhower/arduino-pico` issue 3649 and pull request 3651

This library is unaffected, which is luck as much as judgement. The general
lesson is not: a host can tighten its validation of these fields in a
monthly security update, and a device that sits at the minimum the
specification allows has no margin when that happens. So where a field has
a legal range and the cost of the larger value is a few bytes of alignment
padding, this driver takes the conventional value rather than the smallest
one. `USB_NCM_ALIGNMENT` is the example; it should not be lowered to 1 to
save padding, however correct that would be by the specification.

Three further NCM defects were reported alongside that one, in
`hathach/tinyusb` issue 3916, and all three were checked against this code:
bounds on the IN path computed from the OUT constant (not present here -
`PICO_USB_NCM_NTB_OUT_SIZE` appears only in the receive path, the static
assertions and `GET_NTB_PARAMETERS`), class requests left unanswered rather
than stalled (this driver stalls everything it does not implement), and an
lwIP example setting `netif->mtu` to the Ethernet frame size instead of the
IP MTU (see `LWIP_NETIF_MTU`, which subtracts the header and says why).

### MAC address

NCM requires one, carried as a twelve character uppercase hexadecimal
string descriptor that `iMACAddress` points at (ECM 1.2 section 5.4). It is
derived from the board's unique id with the locally-administered bit set and
the multicast bit cleared, so every board gets a distinct address with no
per-board build - which matters, because hosts cache network settings
against it and two boards sharing one on a machine fails confusingly.

The flash question the proposal raised does not arise: `pico_unique_id`
reads the id *before* `main()` - from the QSPI flash chip on RP2040, from
chip information held in OTP on RP2350 - and caches it, so
`pico_get_unique_board_id()` is a copy out of RAM. Nothing in this driver
touches flash at any time, let alone from interrupt context. Erratum
RP2350-E10, which the proposal flagged, concerns the A2 bootrom failing to
set up flash before checking the partition table during a UF2 drag-and-drop
download; it has nothing to do with runtime reads and does not apply here.
An application that wants a specific address supplies six bytes in
`usb_ncm_config_t` instead.

### Memory and throughput

Main RAM, not DPRAM, is the cost. The bulk pair and the interrupt IN
endpoint take 320 bytes of DPRAM between them; the NTB buffers and the
transmit queue are about 6 KB with the defaults
(`PICO_USB_NCM_NTB_IN_SIZE`, `PICO_USB_NCM_NTB_OUT_SIZE` and
`PICO_USB_NCM_TX_QUEUE_SIZE`, 2048 each). That is why NCM is its own CMake
target: a CDC-only application should not pay for it.

Throughput will disappoint anyone expecting Ethernet. The device is
full-speed only with 64 byte bulk packets, a ceiling of about 1.2 MB/s
before the NTB headers and the packet-at-a-time queueing take their share.
Plan on a few Mbit/s and measure. That is enough for a web configuration
page, a telnet or SSH console, a network console for an emulator, modest
file transfer, or replacing a SLIP or PPP link; it is not enough to pass
real traffic through.

### What NCM does not include

No TCP/IP stack in this driver: its API is whole Ethernet frames, and
`examples/ncm_raw` answers ARP and ICMP echo by hand so that `ping` proves
the path with nothing else involved. A stack is a layer above and a
separate CMake target - see "CDC/NCM with lwIP" below.

Absent from the driver itself, deliberately: NTB-32, CRC mode,
`SET_ETHERNET_MULTICAST_FILTERS` (so `wNumberMCFilters` is zero),
`GET_ETHERNET_STATISTIC`, wake-on-LAN, VLAN, and any ECM or RNDIS function.
`SET_ETHERNET_PACKET_FILTER` is mandatory and is acted on, not merely
recorded.

## CDC/NCM with lwIP

`lwip/usb_ncm_lwip.c`, built as `pico_usb_ncm_lwip`, puts a TCP/IP stack
on the device: it gets its own IP address, answers for it, and an
application can listen on a TCP port. The frame driver above is untouched and knows nothing about
any of it, and an application that wants frames only links none of it -
lwIP is tens of kilobytes of flash and about 29 KB of RAM, which is why the
separation is a CMake target rather than a runtime switch.

lwIP rather than anything else because the Pico SDK already carries it,
`NO_SYS=1` is a well-trodden configuration, and it is the only option with a
maintenance story: uIP is abandoned, picoTCP is dead, and writing a TCP
implementation is a project in itself.

### One context, and what it costs

lwIP is built with `NO_SYS=1`, so it has no locking of its own and every
call into it must come from one context. That single fact shapes the whole
layer:

* The receive path is the **polled** half of the frame API, driven from
  `usb_ncm_lwip_poll()` in the application's main loop.
  `usb_ncm_lwip_init()` sets the NCM `frame_received` callback to NULL and
  leaves it there, because that callback runs in the USB interrupt and a
  call to lwIP from it could land in the middle of the main loop's call and
  corrupt the stack's internal lists. The failure would be rare,
  timing-dependent and horrible to find.
* `sys_check_timeouts()` is called from the same place, so ARP expiry and
  TCP retransmission share the context with everything else.
* Even the link state is deferred. The NCM `data_interface_enabled`
  callback runs in the interrupt, so it records the new state and sets a
  flag; the poll function applies it with `netif_set_link_up()` or
  `netif_set_link_down()`. The host tests check that ordering explicitly,
  because an implementation that called lwIP straight from the callback
  would pass every functional test and fail under load.

This is where an early design decision pays off: the frame API was given both a callback and a polled interface precisely so an
application need not work from interrupt context, and the receive path
already holds frames and NAKs the host until they are read. A main loop
that is briefly busy therefore slows the link rather than dropping
anything.

The cost is latency rather than loss. Frames wait for the main loop, so
anything that blocks there - a `printf()` over a CDC port with no reader,
a busy wait - becomes a network stall. `usb_ncm_lwip_poll()` takes at most
`PICO_USB_NCM_LWIP_FRAMES_PER_POLL` frames in one call so that a burst
cannot starve the rest of the loop, including lwIP's own timers.

### The dispatch point: lwIP is a consumer of frames, not the owner

Every received frame is offered to an optional application callback first,
and only what it does not claim is handed to lwIP as a pbuf. That ordering
is the design, not a convenience, and it is what keeps a raw frame bridge
possible without rewriting the receive path.

The reason is that not everything on an Ethernet link is IP. The intention
for this library is to bridge frames to an emulated Ethernet controller in
a VAX or PDP-11 emulator, where the guest may run DECnet Phase IV or LAT -
each its own Ethernet protocol type, with no IP header anywhere in it, and
neither of them ever meaningful to lwIP. A netif owning the receive path in
the usual way would discard exactly those frames, silently, before any
application code saw them.

So:

* every frame goes to the claim callback first, which may take it by
  protocol type, by destination address, or by any rule of its own;
* what is left goes to lwIP as a pbuf, as it otherwise would;
* injection the other way is already `usb_ncm_write_frame()`.

An emulated controller is then an application that claims everything with
`no_netif` set, and lwIP is never initialised at all. That configuration is
a host test of its own, because it is the acceptance test for this design:
if claim-everything-and-no-stack does not give a working raw bridge, the
dispatch point has not done its job.

Three consequences are honoured below the dispatch point. Nothing assumes
an Ethernet II header with an IP packet behind it, so 802.3 and LLC framing
pass through untouched - LAT uses it. The MTU stays at 1514 bytes of frame
(lwIP's `netif->mtu` is 1500, which is the same thing less the header, and
confusing the two is how a stack ends up emitting frames the driver
refuses). And no source address is ever examined or rewritten: a DECnet node
derives its own Ethernet address from its area and node number, so a guest
will transmit from an address that is legitimately not the one in the
Ethernet Networking descriptor.

One copy is made on the way in, from the frame buffer into a pbuf, rather
than reading straight into a pbuf's payload. That is deliberate: a claimed
frame then costs no pbuf at all, which keeps a bridge claiming every frame
off the pbuf pool entirely. Zero-copy is possible and is not a first step.

### The packet filter

`SET_ETHERNET_PACKET_FILTER` is acted on, and the reason is the bridge rather than throughput: DECnet and
LAT announce services and exchange routing hellos over multicast, and a
device that forwarded or dropped multicast regardless of what the host
asked for would be wrong either way.

The request is about the frames this device forwards *to* the host, so the
filter runs in `usb_ncm_write_frame()`, classifying by destination address:
broadcast needs `BROADCAST`, multicast needs `ALL_MULTICAST` or
`MULTICAST`, this device's own address needs `DIRECTED`, any other unicast
address needs `PROMISCUOUS`. Two things make it safe:

* **Nothing is filtered until the host sends the request.** A host that
  never sends one sees every frame. Without that, a
  recorded filter of zero would mean a silent link.
* **A filtered frame returns `true`.** The frame was accepted and the host
  asked not to be sent it, so there is nothing for the caller to retry;
  returning `false` would have an application retrying for ever or counting
  a send failure that is not one. The drop is counted in
  `usb_ncm_frames_filtered()` instead.

`PICO_USB_NCM_HOST_PACKET_FILTER=0` compiles the whole thing out.

The one judgement call is the `MULTICAST` bit (0x10), which means "the
addresses in the multicast filter list". This device declares
`wNumberMCFilters` as zero and does not support
`SET_ETHERNET_MULTICAST_FILTERS`, so there is no list for a host to have
filled in; read strictly the bit is unsatisfiable and every multicast frame
could be dropped. It is taken here as the host asking for multicast,
because the alternative silently drops the traffic DECnet and LAT depend on
and a host that sets the bit while being offered no list cannot mean
anything narrower by it.

Worth knowing when reading the filter code: in CDC/ECM and NCM,
`iMACAddress` is the address the **host** gives its own network interface
(ECM 1.2 section 5.4). lwIP on the device uses an address derived from it
(`PICO_USB_NCM_LWIP_OWN_MAC`), so a unicast reply to the host is addressed
to `iMACAddress`, which is what `DIRECTED` covers, and `DIRECTED |
BROADCAST` - which Linux and Windows both set - passes everything this
device has to say.

### lwipopts.h

`lib_pico_usb/lwip/lwipopts.h` arrives on the include path with the target,
so an application gets a working configuration without writing one; its own
directory placed on the path first overrides it. Every non-default option
in it carries the reason, because lwIP's footprint and its behaviour under
load are almost entirely that file, and the usual way to get it wrong is to
copy one written for a different link.

This link is a full-speed bulk endpoint pair: 64 bytes a packet, a few
Mbit/s in practice, one peer a few inches away, no router and no
congestion. Small windows and few buffers suit it; the large windows that
cover an internet path's bandwidth-delay product buy nothing and cost RAM
an RP2040 does not have to spare. The sizes are set conservatively - about
26 KB of RAM, of which 12 KB is the pbuf pool and 10 KB the heap - and the
file ends with the numbers to raise for throughput, in order, with the NCM
transfer-block sizes first because they are the biggest lever and they are
not in that file at all.

### What the lwIP layer does not include

No DNS responder, no NTB-32, and no emulated Ethernet controller, which
belongs in the emulator. The HTTP server and iPerf are examples built on
the DHCP client, below.

## CDC/NCM as a DHCP client

A static address suits a private point-to-point link. The DHCP client is
for the other arrangement: the host joins the USB link to a real network, and
the device becomes an ordinary host on it, with a lease from whatever
server the host's own network runs. The purpose is to give a wired board
the reach a Pico W has: an address, a gateway, a resolver and a route out.

### One mode at a time, chosen at build time

`PICO_USB_NCM_LWIP_ADDRESSING` selects static or DHCP client, and nothing
switches at run time. That is not laziness about flexibility: the two
differ in what lwIP itself is compiled with. The client needs `LWIP_DHCP`,
`LWIP_DNS` and a larger pbuf pool, none of which a static build has any
use for. A run-time switch would mean carrying both, which on an RP2040 is
several kilobytes to support a choice nobody makes twice.

The default is the client. A board built from the defaults and plugged
into a prepared host works, and the failure mode of the wrong default is a
device that gets no address - which is the right way round.

### Why a USB device does not serve DHCP

> **A USB device does not serve DHCP. Only a host does.**

It follows from the asymmetry USB already has. The host enumerates, the
device is enumerated; the host owns the bus, and on an NCM link it owns the
upstream path too, because it is the one bridging, sharing or routing. A
device that hands the host its network configuration inverts that.

It is also where the hazard would be. On a host sharing its connection the
link is point-to-point and the host configures its own adapter anyway. On
a bridged host the link joins a real network, which already has a DHCP
server; a second one on the device is a rogue server, which DHCP snooping
exists to shut down. A device-side server is dangerous exactly where it is
useless, and detecting which case applies is guesswork.

The cost is the zero-configuration demonstration: a device plugged into an
unprepared host cannot be reached until the host shares its network.
`LWIP_AUTOIP` is off in `lwip/lwipopts.h` for the same reason: a
link-local address on an unconfigured host looks like success and reaches
nothing.

`PICO_USB_NCM_LWIP_WATCH_LINK` (off by default) reports whether the host
has bridged the link, which is hard to establish from the host side.
Nothing in the library acts on it.

### IPv4 only

IPv6 frames are discarded in `dispatch_frame()` before lwIP sees them, with
a counter, and an application's `claim_frame` still gets first refusal so a
bridge to an emulated network card can take them. The scope was set
deliberately: a bridged link carries a continuous background of router
advertisements and neighbour discovery multicast, none of which this device
has any use for, and discarding it two function calls after the USB
interrupt is cheaper than letting lwIP's IPv6 input path decide the same
thing. `docs/HOST_SETUP.md`, IPv6, says how to stop most of it at the
host instead.

### What takes so long, and why it is left alone

From link up to an address is not the second a DHCP exchange takes. lwIP
runs duplicate address detection on the offered address by the method in
RFC 5227 - wait, three ARP probes a second or two apart, wait again - which
is several seconds, and the SNTP client then adds a randomised startup
delay of its own.

Both are left on. On a bridged link the address came from a real server on
a real network, and a device that bound without checking would be taking an
address somebody else might hold; the startup delay is what stops a rack of
these boards arriving at a public NTP server as one burst. The cost is that
"is it working?" cannot be answered for the best part of a minute, which is
why `examples/ncm_ntp` reports the stage it has reached on both the LED and
the console rather than only the outcome.

It also cost a long debugging session on the host tests. The fake DHCP
server waited four seconds for the lease to appear, which was generous for
the exchange and nowhere near enough for the address check, and the
conclusion drawn from that was that the client was broken. It was not. The
lesson is the same as for tests written from the same assumption as the
code: a timeout chosen from what
the author expected to happen is an assumption like any other.

### The always-on timer needs its oscillator measured

`examples/ncm_ntp` trims the RP2350 always-on timer to a measured LPOSC
frequency rather than taking the SDK's convenience call, and the reason is
worth recording because it applies to anything using that timer.

`powman_timer_set_1khz_tick_source_lposc()` divides LPOSC to a millisecond
tick on the assumption that it runs at exactly 32.768 kHz. LPOSC is an
untrimmed on-chip ring oscillator; on the board this was developed against
the error was measured at around 5600 ppm, twenty seconds an hour. An
hourly NTP correction hides that. A board without a network does not.

The frequency counter can measure LPOSC against the crystal-derived
reference, and `powman_timer_set_1khz_tick_source_lposc_with_hz()` takes
the result, so the fix is a few lines and no new hardware. The counter's
own resolution is the limit - its result register carries kHz in five
fractional bits, which is 31.25 Hz or about 950 ppm on this source - so
the trim bounds the error at roughly two seconds an hour rather than
eliminating it. For better than that, the always-on timer can be compared
against the system timer over a window of tens of seconds, which is what
the example also does and reports.

The general point: a divider configured from a nominal frequency is a
measurement someone else took, on another part, at another temperature.
Where the hardware can measure the real figure in a few milliseconds,
assuming the nominal one is a choice rather than a default.
## A server on the device

With an address on the host's network, the device can also accept
connections: `examples/ncm_http` serves one page over TCP 80 saying
what the board knows about itself. The clock, the lease, the frame counters
and the lwIP heap figure - everything the CDC console's counters screen
shows - in a browser on the machine the board is plugged into.

Most of it is application code and belongs in that example rather than
here. Three things are design points, and the first two are the
single-context rule arriving somewhere it has consequences.

### Everything is still one context, and now it is callbacks

lwIP under `NO_SYS=1` may be called from one context only, which for this
library is the main loop that calls `usb_ncm_lwip_poll()`. A DHCP exchange
or an SNTP client honours that easily. A TCP server has state that lives across many calls into the stack - a
half-read request, a half-written response - and the temptation is to
service it from somewhere convenient.

There is nowhere convenient. `tcp_accept`, `tcp_recv`, `tcp_sent`,
`tcp_poll` and `tcp_err` are all reached from inside
`usb_ncm_lwip_poll()`, every one of them, and so is the retry of a write
that returned `ERR_MEM`. Nothing in the server runs anywhere else, and the
consequence worth stating is the one that bites: **anything that blocks the
main loop is a page that half loads**. A `printf()` to a CDC port with no
reader is the specific hazard, and the example prints only while its
console is connected for exactly that reason.

The second consequence is that no race analysis is needed, and that is
worth writing down rather than leaving to be rediscovered.
`USB_IRQ_CORE=1` moves the USB *interrupt* to the other core; it does not
move lwIP, which stays on whichever core runs `main()`. The interrupt
touches neither lwIP nor any HTTP state - the frame path between them is
the NCM driver's own lock-free ring - so there is no shared mutable state
between the two cores in the server at all. The one thing read from two
contexts is the always-on timer, which has a mutex over it for the reason
`examples/ncm_ntp` gives.

### Buffer ownership: who owns the bytes until they are acknowledged

`tcp_write()` takes a pointer and a length, and `TCP_WRITE_FLAG_COPY`
decides whether lwIP takes a copy or keeps the pointer. Keeping the pointer
is free and is the obvious thing to do when the data is already in a
buffer that is not going anywhere - which is exactly the situation here,
since each connection's response lives in its own slot and the slot is not
released until the response has been acknowledged.

The example copies anyway, and the reason is worth recording because it is
the general shape of a zero-copy decision rather than a fact about HTTP.

The lifetime that matters is not "until the response is acknowledged". It
is "until nothing in lwIP refers to these bytes any more", and those two
are the same only on the path where everything goes right. Every error path
- `tcp_abort()` on a write that failed, the link going down and every
connection being torn down with it, an idle connection timed out - gives
the slot back at a moment chosen by the thing that went wrong. Each of
those paths does purge lwIP's queues first, and so each of them is correct
today; but *correct because five separate paths each remember to* is a
different thing from correct, and what the fifth one would produce if
someone added it and forgot is the next connection's page overwriting the
unacknowledged segments of the last one. Intermittently, under load, with
nothing in any counter to say so.

Copying costs `MEM_SIZE`: every byte queued for sending is a byte of
lwIP's heap, which is why `examples/ncm_http/http_lwipopts.h` raises it
from 10 KB to 16 KB, and the arithmetic for that is in the file. What it
buys is a cleanup rule that fits in one sentence - *the slot is free the
moment nothing is listening on the connection* - and that can be checked
by reading each path rather than by reasoning about what lwIP still holds.
On a link with about a megabyte a second to spare and a page of two
kilobytes, that is the right side of the trade. It would not be on a device
streaming from flash, and the comment at the `tcp_write()` call says which
consideration would reverse it.

### A response that does not fit, and a write that is refused

Two cases that look like error handling and are really the same piece of
state: where in the response the sender has got to.

A response larger than `tcp_sndbuf()` cannot be handed over in one call,
so the position has to survive between calls - and the thing that comes
back to continue it is lwIP's `sent` callback, which is the far end having
acknowledged something and made room. A position in a local variable would
make that impossible, which is why it is in the response.

`tcp_write()` returning `ERR_MEM` is the heap or the segment pool
momentarily exhausted with *nothing queued* - not a broken connection. So
the position must not move, and the same bytes go out on the next attempt,
which arrives from the `poll` callback a second later. Treating `ERR_MEM`
as an error would abort a connection that was about to work, and the
symptom would be a page that loads nine times out of ten: a failure rate
rather than a failure, which is the most expensive kind to find.

Three positions are therefore tracked and they are three different things:
how much has been handed to `tcp_write()` and accepted, how much the far
end has acknowledged, and how much there is in total. Closing on the first
rather than the second would discard the tail of the page, because lwIP
copies and sends afterwards.

### What the server does not include

No HTTPS - there is no room for TLS on an RP2040 next to this and no
certificate story for a device with no clock until NTP answers. No POST and
nothing that changes anything: the page is a status page, and a device that
accepted configuration over an unauthenticated HTTP connection on a
possibly-bridged network would be a worse idea than it looks. No
keep-alive, no compression, and no second page.
`pico_lwip_http` is deliberately not used; the reasoning is in
`examples/ncm_http/main.c` and comes down to a static filesystem being no
use for a page where every byte is a reading.

`iperf` was on that list and has since left it, as `examples/ncm_iperf` -
a separate example rather than a mode of this one, because a throughput
measurement wants the link to itself and a status page that refreshes every
five seconds during a test would be measured along with it. It uses lwIP's
own `lwiperf` through the SDK's `pico_lwip_iperf` target, so it adds no
dependency this project has to carry, and it is the first example here to
override the library's lwIP settings rather than only add to them: the
default 2920-byte TCP window is sized for a device that sends a few
datagrams an hour and would otherwise be the thing a throughput figure
measured. `examples/ncm_iperf/iperf_lwipopts.h` has the bandwidth-delay
arithmetic.

### The specification itself

`docs/NCM_SPEC.md` is a reading of the USB-IF NCM specification set against
what this library implements: the capability bits and request codes it
declares and answers, the NTB parameters it reports and why those values,
and what it deliberately does not implement. Worth having because the spec
is awkward to obtain - CDC 1.2 and NCM 1.0 are ZIPs behind an adopters
click-through, where NCM 1.1 is served as a plain PDF - and because the
useful question when reading it is which parts we use rather than what the
class can do in principle. The February 2026 errata archive has since been
obtained and audited against this library in §7 of that document; it
changes nothing here, and the audit records how that was established rather
than assumed.

Two sentences in that document account for a day of hardware debugging
each, and both are recorded there beside the code they caught out.

## Mass storage

One interface (08h / 06h / 50h: SCSI transparent command set over
Bulk-Only Transport) with a 64 byte bulk pair, no IAD, one logical unit.
Every host drives it in-box; Windows needs no Microsoft OS descriptor.

### Interrupt for the protocol, async context for the medium

The whole of BOT and SCSI runs in the USB interrupt: CBW in, data, CSW
out, one 64 byte packet at a time with no transfer buffer. Data comes
from, and goes to, the medium a packet at a time through `read()` and
`write()`. What cannot be done in the USB interrupt is the medium's to
defer: `write()` returns `USB_MSC_IO_BUSY`, the packet is held with the
endpoint's ordinary flow control (the host is NAKed), and a worker does
the slow work and resumes the endpoint. A command that must write back
before it reports - SYNCHRONIZE CACHE, WRITE with FUA, an eject - holds
its CSW the same way. Nothing blocks, and nothing is copied twice.

The worker is a when-pending worker in an SDK async context, which the
interrupt marks pending with `async_context_set_work_pending()` - the one
async context call that is safe from any interrupt on either core. It is
woken when a write is held, when a command wants a write-back, and when a
WRITE ends (which arms the idle write-back). The idle write-back is an
at-time worker, re-armed from the time of the last write.

Driving it from SOF instead was considered and rejected. Running the
write-back inside the USB interrupt meant calling `flash_safe_execute()`
there, and the multicore lockout holds an SDK mutex for its whole
handshake: thread code holding it when the interrupt arrived would leave
the interrupt spinning to the timeout. There is no SOF while suspended,
so the idle write-back would wait for the resume. And a medium that can
only run inside the USB interrupt rules out an SD card that waits for its
DMA.

The default threadsafe-background context runs the worker in a
low-priority interrupt on the core that created it, which is the
arrangement the SDK's own BTstack flash storage uses for its
`flash_safe_execute()` calls on the Pico W. With USB on core 1
(`usb_device_init_on_core1()`) the context is still created on core 0,
so the write-back runs there and core 1, set up as a lockout victim, is
held out of flash. The mutex hazard remains in a smaller form: an
application `flash_safe_execute()` on the same core should run through
the context, and a write-back that cannot get the lockout keeps its
sector dirty for the next try rather than dropping it.

### The thirteen cases

BOT section 6.7 lists thirteen combinations of what the host expects and
what the device intends. They reduce to two rules in `start_data()` and
`end_data_phase()`. A data phase in the wrong direction, or one the host
did not allow for, is a phase error with no data. One longer than the
host allows gets the host's share and a phase error. One shorter than the
host expects ends with the host's endpoint halted and the shortfall in
the CSW's residue. IN is halted only once its queued packets have gone,
since a halt aborts the buffers. An invalid CBW halts both endpoints until
the class reset, and a CLEAR_FEATURE before it is undone (BOT 6.6.1).

### The flash medium

A flash sector is 4 KB and a block 512 bytes, so a block write is a
read-modify-write of a sector. One sector is cached in RAM (4 KB, the
medium's only buffer). Writing back costs an erase only when it has to:
a sector compared equal is skipped, and one whose bits only clear is
programmed page by page without erasing. FAT updates rewriting the same
FAT sector repeatedly mostly fall into the second case.

Writing back runs inside `flash_safe_execute()`: interrupts off on this
core, the other core locked out, and the cache therefore still. The
cache's identity changes only under the USB spin lock, which the
interrupt holds around each packet's copy. A packet that races a
write-back marks the cache dirty again after its copy, so it is written
back next time rather than lost.

There is one cache, not one per open file, so writes alternating between
sectors - data, FAT, directory - each cost a write-back. That keeps RAM
at 4 KB; a second cache sector would halve the write-backs for a single
file copy.

Linux's `usb-storage` sets `skip_ms_page_8` for every disk, so `sd` never
reads the caching page, assumes write-through, and never sends
SYNCHRONIZE CACHE (unless the device has the `US_FL_WRITE_CACHE` quirk).
The idle write-back, `PICO_USB_MSC_IDLE_FLUSH_MS` after the last write, is
what bounds the loss if the cable is pulled; macOS and Windows sync, and
the caching page reports WCE so that hosts which read it do too.

### Orderly disconnect

BOT has no interrupt endpoint, so unlike CDC and NCM there is no goodbye
to deliver: the host learns of a missing medium only from a command it
sends. The orderly disconnect therefore aims at losing nothing.
`detach_begin()` makes every medium command answer NOT READY, so nothing
new reaches the cache. `detach_pending()` runs the service in the context
(`async_context_execute_sync()`) - a WRITE in progress may be holding a
packet for it - writes the cache back, and
stays true until no command is between its CBW and its collected CSW. The
write-back happens on every poll rather than once at the end, because a
host that stops mid-command keeps the wait going to its timeout, and an
earlier command's data must not wait with it.

### Reconnecting after a host power-off

udisks' power-off (a Linux desktop's "Eject" for a USB disk) sends
SYNCHRONIZE CACHE and START STOP UNIT, then writes to the device's
`remove` attribute: the kernel marks the port as holding a removed device
and disables it. To the device that is a suspend that never ends. The
kernel forgets the removal on a connect change, so dropping the pull-up
and raising it again is enough for a fresh enumeration.

It is off by default (`PICO_USB_MSC_RECONNECT_MS` 0): a disk the user
ejected should stay ejected unless the application decides otherwise. A
suspend alone is not enough to act on, since a sleeping host suspends
too. The interrupt arms the reconnect only for a suspend starting within
`PICO_USB_MSC_RECONNECT_ARM_MS` of a stop or eject; a plain eject keeps
the host polling with TEST UNIT READY, so the bus does not go quiet. The
worker then waits `PICO_USB_MSC_RECONNECT_MS`, gives up if the host has
resumed, and otherwise disconnects, undoes the host's eject, and connects
again after `PICO_USB_MSC_RECONNECT_GAP_MS`. All of it runs in the async
context; `usb_device_disconnect()` and `usb_device_connect()` work from
there on either core.

### Format

A blank disk (first block all 0xFF) is formatted FAT12 at start-up: no
MBR, one reserved block, two FATs, the smallest cluster that keeps under
4085 clusters. Only the first few sectors are written. FAT12 because the
default disk is 1024 blocks, and FAT16 needs at least 4085 clusters.

### What mass storage does not include

The commands it does answer are in [MSC_SCSI.md](MSC_SCSI.md).

More than one logical unit, READ(12)/WRITE(12) and 16 byte CDBs (a 2 TB
limit is not reached by flash), MODE SELECT, VERIFY with BYTCHK, and
UASP. An SD card medium would be a `usb_msc_medium_ops_t` of its own.

## Microsoft OS descriptors

Windows picks a driver for a function from its class, subclass and protocol
codes. Where that is not enough, a device can offer a *compatible ID* for
Windows to match on instead, which saves the host needing an INF file. The
case this exists for is CDC/NCM: Windows 11 binds its in-box `UsbNcm.sys`
from the class codes, but Windows 10 does not reliably do so and matches on
the compatible ID `WINNCM`.

`core/usb_ms_os.c` implements version 1.0 of the mechanism, in two steps:

1. The host asks for the string descriptor at index `0xEE`. The reply
   carries the signature `MSFT100` and the vendor request code to use next.
2. The host sends that vendor request to the device with `wIndex` `0x0004`
   and gets the extended compatible ID descriptor: a 16-byte header then one
   24-byte section per function, each naming its first interface number and
   its compatible ID.

A class driver opts in by setting `ms_compatible_id` in its
`usb_class_driver_t`. When no registered driver sets one, both the string
and the vendor request stall, which is the correct answer for a device with
nothing to declare. CDC/ACM and HID set nothing, since Windows already
matches them; `ncm/usb_ncm.c` sets `USB_MS_OS_COMPAT_ID_NCM`, and is the
reason the mechanism exists.

Version 1.0 rather than 2.0 on purpose: 2.0 lives in a binary object store,
which needs `bcdUSB` at 0x0201 and a BOS descriptor this device otherwise
has no use for, and 1.0 is what the Linux NCM gadget uses for the same job.
`PICO_USB_MS_OS_DESCRIPTORS` compiles the whole thing out, and
`PICO_USB_MS_OS_VENDOR_CODE` changes the request code.

Version 1.0 has been confirmed sufficient in practice, not only in theory:
on Windows 10 22H2 build 19045 the `osvc` cache held `01 5E` for a build
that bound `UsbNcm.sys`, and that machine carries `UsbNcm.sys` and
`usbncm.inf` dated 2019. The widely repeated advice that Windows 10 needs
version 2.0 does not hold here, and is not a reason to add a BOS descriptor
and move `bcdUSB` to 0x0201.

Worth knowing when testing on Windows: the result of the `0xEE` request is
cached in the registry against the vendor and product ID. A device that
stalled it once is never asked again until the cached entry is cleared, so
one failed first enumeration looks exactly like a descriptor fault for ever
afterwards - and a host-side descriptor dumper will still read the `0xEE`
string perfectly while Windows refuses to ask for it. `HOST_WINDOWS.md`,
*Recovering the machine*, has the key, the commands and the symptoms.

## What is deliberately not here

USB host, PIO USB, isochronous endpoints, high speed, and vendor classes.
The core allocates DPRAM for isochronous packet sizes, so those can be
added without changing the structure.

Alternate settings are a class driver's business, not the core's: the core
answers `GET_INTERFACE` with 0 and accepts only `SET_INTERFACE(0)`, and a
class that has more than one setting intercepts both in its own
`control_request()` first. `ncm/usb_ncm.c` is the worked example. An
endpoint closed and reopened that way keeps the DPRAM it had rather than
taking more, so a host cycling an interface between its settings - which
`ip link set up` and `down` do on Linux - cannot slowly exhaust it.

Two parts of the library write flash: the SSH server stores its host key
once, before USB starts (`sshd/sshd_storage_flash.c`), and the flash disk
writes whenever the host does (`msc/usb_msc_flash.c`). Nothing else
persists anything: the MAC comes from the board's unique ID on every boot,
the clock `examples/ncm_ntp` sets lives in the always-on timer, and
`examples/ncm_http` builds its page from readings taken per request.

Both follow `PICO_FLASH_BANK_STORAGE_OFFSET` in the SDK's
`pico/btstack_flash_bank.h`, so **RP2350-E10** is covered: on A2 silicon a
UF2 download also writes the last sector, which is left alone when
`PICO_RP2350_A2_SUPPORTED` is set. From the top of flash: that sector (A2
support only), two sectors of Bluetooth storage, the host key sector, then
the disk.

## Adding a class

Implement a `usb_class_driver_t`:

```c
static const usb_class_driver_t my_driver = {
    .name = "my class",
    .interface_count = 1,
    .build_descriptors = my_build_descriptors,  // write interface + endpoint descriptors
    .configured = my_configured,                // open endpoints with usb_endpoint_open()
    .control_request = my_control_request,      // class requests; reply via usb_control.h
    .ms_compatible_id = NULL,                   // or "WINNCM" etc. if Windows needs the hint
    .detach_begin = NULL,                       // optional: tell the host before a disconnect
    .detach_pending = NULL,                     // optional: true until the host has heard it
};
```

`detach_begin()` and `detach_pending()` run in thread context during
`usb_device_orderly_disconnect()`. The first queues the goodbye (by
`usb_endpoint_request_service()`, like any thread-side change) and sets a
flag the driver checks, so that nothing raises the state again until
`configured(false)`, where the flag is cleared. The second is polled every
millisecond; return true while the host has yet to collect the notification
(`usb_endpoint_in_is_idle()` on the interrupt endpoint is the test) or
while any courtesy dwell lasts. Return false once not configured: a bus
reset during the wait ends it. See the CDC and NCM drivers.

and register an instance with `usb_class_register(&my_driver, &instance)`
before `usb_device_init()`. The HID driver (`hid/usb_hid.c`) is the short
example, the CDC driver (`cdc/usb_cdc.c`) the fuller one, and the NCM
driver (`ncm/usb_ncm.c`) the one to read for alternate settings, a framing
layer over the bulk endpoints, and validating what the host sends.

Three things a driver handing data to and from the application should know.
Use `usb_endpoint_request_service()` and `usb_endpoint_out_resume()` for
anything that has to reach the interrupt from thread code, since those are
the only two calls safe from either core. Prefer a ring buffer for the
hand-over itself: each side then advances only its own index and the
barriers are inside it (a ring with two writers, or one the interrupt
clears, also needs a lock, as `usb_lock_enter()` in `core/usb_platform.h`), and a count plus an index that both sides write is
how a driver ends up applying a stale index to fresh data. If a hand-over
really cannot be a ring buffer, `usb_endpoint_memory_barrier()` is there to
order the data against the flag that publishes it, on both sides. And a
driver streaming a message across several packets should take the `halted`
callback, because a halt throws away whatever was in flight.
