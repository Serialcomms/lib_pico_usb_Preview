/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The lwIP settings for examples/ncm_iperf, reached through the library's
 * lwipopts.h rather than replacing it:
 *
 *   cmake -DPICO_USB_NCM_LWIPOPTS_EXTRA='"iperf_lwipopts.h"' ...
 *
 * which the example's CMakeLists.txt does.
 *
 *
 * WHY THIS FILE UNDEFINES THINGS, WHICH NO OTHER EXAMPLE DOES
 *
 * lib_pico_usb/lwip/lwipopts.h says plainly that it is the authority on the
 * link and that an application which disagrees with it "should have to say
 * so by undefining first". This is that application, and it is the only one
 * in the tree that genuinely disagrees.
 *
 * The reason is that the library's defaults are sized for a device that
 * sends a few datagrams an hour - a DHCP exchange, an NTP request, a web
 * page - where a small TCP window costs nothing and the RAM saved is worth
 * having. Measuring throughput is the one job where those defaults are
 * themselves the thing being measured, and leaving them alone would produce
 * a number that described this header rather than the USB link.
 *
 * Every override below is therefore an override on purpose, with the
 * arithmetic that chose it written out, and every one is a CMake option so
 * that the sweep this example exists to support does not need a source
 * edit. Nothing here changes the library or any other example.
 *
 *
 * DO NOT COPY THIS FILE INTO ANOTHER PROJECT
 *
 * It is tempting, because it is the only worked example in the tree of
 * overriding the library's lwIP settings. But it is tuned for exactly one
 * saturating TCP stream with a console that is not being read, and two of
 * the settings below will do harm somewhere else:
 *
 *   TCP_STATS 1              instrumentation for the counters screen, and
 *                            code and RAM spent for nothing in a build that
 *                            never prints them.
 *
 *   TCP_WND 8 * TCP_MSS      per connection, not per device. This example
 *                            has one connection. A server with three slots
 *                            reserves three windows, and the pbuf pool has
 *                            to cover all of them - see the relation noted
 *                            in the library's lwipopts.h.
 *
 * What does carry over is the other half of the tuning, and it is not in
 * this file: PICO_USB_NCM_NTB_IN_SIZE, PICO_USB_NCM_NTB_OUT_SIZE and
 * PICO_USB_NCM_TX_QUEUE_SIZE in usb_config.h. Those describe the USB
 * transport and the host's cdc_ncm driver rather than anything about the
 * application, so they apply to any workload moving bulk data, and their
 * measured knees are documented where they are defined. Raise those first.
 *
 * The one rule they come with: the transmit queue must be able to hold as
 * many frames as the transmit block is sized for, because the interrupt can
 * only pack a block from what has been queued. A block larger than the
 * queue can feed is RAM that nothing can reach, which is a mistake this
 * tree has already made once in examples/ncm_http.
 *
 *
 * THE ARITHMETIC THAT MATTERS: BANDWIDTH-DELAY PRODUCT
 *
 * A TCP sender may have at most one receive window of data unacknowledged,
 * so the window divided by the round-trip time is a hard ceiling on
 * throughput no matter how fast the wire is:
 *
 *   throughput <= TCP_WND / RTT
 *
 * The library's default window is 2 * TCP_MSS, which is 2920 bytes. Against
 * the RP2040's and RP2350's full-speed USB, whose bulk ceiling is about
 * 1.216 MB/s, that window is spent in 2.4 ms - so any round trip longer
 * than 2.4 ms makes the window the limit rather than the bus:
 *
 *   RTT     2920-byte ceiling      11680-byte ceiling
 *   1 ms    23.4 Mbit/s            93 Mbit/s        (bus-limited)
 *   2 ms    11.7 Mbit/s            47 Mbit/s        (bus-limited)
 *   5 ms     4.7 Mbit/s            18.7 Mbit/s      (bus-limited)
 *  10 ms     2.3 Mbit/s             9.3 Mbit/s      (about the bus ceiling)
 *
 * USB is frame-quantised at 1 ms and host NCM drivers batch deliberately,
 * so a round trip of several milliseconds is the expectation here, not a
 * sign of trouble. The default window would then cap the measurement at
 * well under half the bus - and the number would look like a device fault
 * while being arithmetic.
 *
 *
 * THE ABOVE WAS A PREDICTION. IT HAS SINCE BEEN MEASURED AND IT HOLDS.
 *
 * The round trip is **5.35 ms inbound and 3.60 ms outbound**, obtained by
 * running at 2 × MSS - where the window is the binding constraint - and
 * solving window / throughput for it. The table predicted 4.7 Mbit/s for a
 * 2,920-byte window at 5 ms; the measurement was 4.37 Mbit/s at 5.35 ms,
 * which is within 8% and errs in the direction the extra 0.35 ms explains.
 *
 * So the whole window sweep, with the transmit queue at 8192:
 *
 *   2 × MSS    4368 kbit/s in (45%),  6480 out (67%)
 *   8 × MSS    6544 kbit/s in (67%),  7456 out (77%)
 *  16 × MSS    6576 kbit/s in (68%)
 *
 * **Eight is at or just past the knee and is therefore the right default**,
 * which is now a measurement rather than the guess this file started as.
 * Sixteen gains nothing because at 11,680 bytes and 5.35 ms the
 * window-bound ceiling is 17.5 Mbit/s, well above the 9.73 the bus can
 * carry - so the bus binds first. Two costs 33% inbound, and the 9.8 KB of
 * RAM it would return is not worth a third of the rate.
 *
 * One effect the arithmetic above does not capture: at 2 × MSS this device
 * ACKs essentially every segment, where at 8 it ACKs one in two. A
 * two-segment window leaves no room to sit on an ACK, so a small window
 * drives the ACK rate up as well as capping the data in flight, and the
 * two compound.
 */

#ifndef NCM_IPERF_LWIPOPTS_H
#define NCM_IPERF_LWIPOPTS_H

/* ------------------------------------------------------------------------- */
/* The TCP window, both ways                                                 */
/* ------------------------------------------------------------------------- */

/* In units of TCP_MSS, which the library sets to 1460 and this file leaves
 * alone - the MSS follows the Ethernet MTU and is not a tuning knob.
 *
 *   cmake -DIPERF_TCP_WND_SEGMENTS=4 ...
 *
 * The sweep this example was written for, and it has been run: throughput
 * climbs steeply from 2 to 8 and then stops, because at 8 the bus becomes
 * the limit instead. 8 is the knee. The header comment above has the
 * figures and the round trip they yield. */
#ifndef IPERF_TCP_WND_SEGMENTS
#define IPERF_TCP_WND_SEGMENTS      8
#endif

#undef TCP_WND
#define TCP_WND                     (IPERF_TCP_WND_SEGMENTS * TCP_MSS)

/* The send buffer is the same arithmetic in the other direction: it bounds
 * what a device-to-host test can have in flight. Kept equal to the receive
 * window so that the two directions are measured on equal terms and a
 * difference between them is the stack or the bus rather than this file. */
#undef TCP_SND_BUF
#define TCP_SND_BUF                 (IPERF_TCP_WND_SEGMENTS * TCP_MSS)

/* lwIP's own check is that this covers the send buffer with room to spare,
 * and it asserts at init if it does not. Derived rather than set so that
 * raising the window above cannot leave this behind - which is a failed
 * assertion at start-up on a board with no debugger attached, i.e. a board
 * that simply does nothing. */
#undef TCP_SND_QUEUELEN
#define TCP_SND_QUEUELEN            ((4 * TCP_SND_BUF) / TCP_MSS)

/* ------------------------------------------------------------------------- */
/* The pools the window is actually made of                                  */
/* ------------------------------------------------------------------------- */

/* A window is a promise, and these are what has to be available to keep it.
 * Raising TCP_WND without raising these produces the worst of both: lwIP
 * advertises a window it cannot hold, drops what arrives, and the
 * measurement becomes a study of retransmission.
 *
 * Segments: one per MSS in flight in each direction, plus headroom for the
 * retransmission queue holding a copy. Four times the window is lwIP's own
 * rule of thumb and is cheap - a pcb segment is a few dozen bytes, not a
 * buffer. */
#ifndef IPERF_MEMP_NUM_TCP_SEG
#define IPERF_MEMP_NUM_TCP_SEG      (4 * IPERF_TCP_WND_SEGMENTS)
#endif

#undef MEMP_NUM_TCP_SEG
#define MEMP_NUM_TCP_SEG            IPERF_MEMP_NUM_TCP_SEG

/* Receive buffers, and the real RAM cost on this example: each one is
 * PBUF_POOL_BUFSIZE, which the library sets to 1536. The pool has to hold a
 * window's worth of arriving data plus whatever the USB receive path has
 * handed over and lwIP has not yet consumed, so a window of segments wants
 * rather more than a segment's worth of buffers.
 *
 * Twelve more than the window, by default, which at 1536 bytes each is
 * 30 KB for a window of 8. That is affordable on both chips but is not
 * nothing on an RP2040 with 264 KB, so it is an option and the build prints
 * the total.
 *
 *   cmake -DIPERF_PBUF_POOL_SIZE=16 ... */
#ifndef IPERF_PBUF_POOL_SIZE
#define IPERF_PBUF_POOL_SIZE        (IPERF_TCP_WND_SEGMENTS + 12)
#endif

#undef PBUF_POOL_SIZE
#define PBUF_POOL_SIZE              IPERF_PBUF_POOL_SIZE

/* ------------------------------------------------------------------------- */
/* The heap                                                                  */
/* ------------------------------------------------------------------------- */

/* Not overridden, and this entry records why rather than being deleted.
 *
 * lwiperf takes its per-test state from the lwIP heap through mem_malloc,
 * and a test that cannot get it does not start - silently, because a failed
 * allocation inside lwiperf is a return rather than anything printed. That
 * argued for headroom, so this file originally raised MEM_SIZE to 16 KB
 * against the library's 10.
 *
 * The first measured run settled it: a 24 MB transfer at 6.5 Mbit/s reached
 * a high-water mark of **548 bytes**. The reason the guess was so far out is
 * that almost nothing a throughput test needs comes from this heap -
 * PBUF_POOL and MEMP_NUM_TCP_SEG are static MEMP pools, sized separately
 * above - so raising it bought 6 KB of RAM that could never be used.
 *
 * The library's 10 KB therefore stands, and this stays an option for a
 * sweep that finds a need for it. The counters screen reports high-water
 * use against whatever is in force, so the figure above can be re-checked
 * rather than trusted. */
#ifdef IPERF_MEM_SIZE
#undef MEM_SIZE
#define MEM_SIZE                    IPERF_MEM_SIZE
#endif

/* ------------------------------------------------------------------------- */
/* lwiperf itself                                                            */
/* ------------------------------------------------------------------------- */

/* How long lwiperf lets a test sit idle before abandoning it. The default
 * is 10 seconds, which is also roughly how long a default iPerf 2 run
 * lasts, so a host that pauses - a laptop that sleeps mid-test, which
 * happens - can see the test aborted rather than resumed. Thirty seconds
 * costs nothing and makes an aborted test mean something went wrong. */
#ifndef LWIPERF_TCP_MAX_IDLE_SEC
#define LWIPERF_TCP_MAX_IDLE_SEC    30
#endif

/* Checking the received pattern costs a comparison per byte on the receive
 * path, which on a throughput measurement is measuring the comparison.
 * Off by default, and worth turning on once to establish that the link is
 * not corrupting anything:
 *
 *   cmake -DIPERF_CHECK_RX_DATA=1 ... */
#ifndef IPERF_CHECK_RX_DATA
#define IPERF_CHECK_RX_DATA         0
#endif

#define LWIPERF_CHECK_RX_DATA       IPERF_CHECK_RX_DATA

/* ------------------------------------------------------------------------- */
/* Statistics                                                                */
/* ------------------------------------------------------------------------- */

/* The library already turns LWIP_STATS and LINK_STATS on, which is what
 * lets the counters screen report dropped frames and heap use. TCP_STATS
 * adds the per-protocol segment and error counts.
 *
 * What it does NOT add is a retransmission count, which is what one would
 * reach for first and which lwIP does not have at all: struct stats_proto
 * in lwip/stats.h carries xmit, recv, fw, drop, chkerr, lenerr, memerr,
 * rterr, proterr, opterr, err and cachehit, and nothing counts a segment
 * sent twice. main.c therefore infers it, by comparing the segments a test
 * used against the fewest it could have used, and segments_since_mark()
 * there explains the arithmetic. The distinction matters because the thing
 * being inferred - a link that is losing data while TCP hides it from the
 * throughput figure - is the single most useful thing to know when a
 * measurement disappoints.
 *
 * No #undef here: unlike everything above, the library does not set this
 * one, so this is an addition rather than a disagreement. */
#define TCP_STATS                   1

#endif /* NCM_IPERF_LWIPOPTS_H */
