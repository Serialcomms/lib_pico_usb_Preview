# Glossary

Abbreviations and terms used across this project's documents.

## Networking

| Term | Meaning |
|---|---|
| ACD | Address Conflict Detection: lwIP probes an offered address with ARP before using it |
| ACK | TCP acknowledgement |
| ARP | Address Resolution Protocol: finds the MAC address for an IPv4 address |
| DHCP | Dynamic Host Configuration Protocol: hands out IP addresses |
| DNAT | Destination NAT: rewrites the destination address, used for port forwarding |
| DNS | Domain Name System |
| HTTP, HTTPS | Hypertext Transfer Protocol, plain and over TLS |
| ICMP | Internet Control Message Protocol: ping |
| IGMP | Internet Group Management Protocol: joins multicast groups; mDNS needs it |
| IP, IPv4, IPv6 | Internet Protocol, versions 4 and 6 |
| Keepalive | TCP probes on an idle connection, which detect a peer that has gone away |
| L2 | Layer 2, the Ethernet frame layer; a bridge joins networks here |
| LAN | Local area network |
| lwIP | Lightweight IP: the TCP/IP stack used by the examples |
| MAC | Media Access Control address: the 48-bit Ethernet hardware address |
| mDNS | Multicast DNS: resolves `name.local` without a DNS server (RFC 6762) |
| MSS | Maximum Segment Size: largest TCP payload per segment (1460 bytes here) |
| MTU | Maximum Transmission Unit: largest IP packet per frame (1500 bytes) |
| NAT | Network Address Translation: the host shares its address with the device |
| NTP, SNTP | Network Time Protocol, and its Simple subset used by the examples |
| RFC | Request for Comments: the numbered Internet standards documents |
| RTT | Round-trip time |
| TCP | Transmission Control Protocol |
| TLS | Transport Layer Security: the encryption under HTTPS |
| UDP | User Datagram Protocol |
| VLAN | Virtual LAN |

## USB

| Term | Meaning |
|---|---|
| BOS | Binary device Object Store descriptor |
| BOT | Bulk-Only Transport: mass storage commands, data and status over one bulk pair |
| BOOTSEL | The Pico's boot ROM mass-storage mode, entered by holding the BOOTSEL button |
| CBW, CSW | Command Block Wrapper and Command Status Wrapper: BOT's 31 byte command and 13 byte status |
| CDC | Communications Device Class |
| CDC-ACM | CDC Abstract Control Model: a USB serial port |
| CDC-ECM | CDC Ethernet Control Model: the older USB Ethernet class; Windows has no in-box driver for it |
| CDC-NCM | CDC Network Control Model: USB Ethernet with several frames per transfer |
| Data toggle | DATA0/DATA1 alternation that lets each side discard a repeated packet; `CLEAR_FEATURE(ENDPOINT_HALT)` resets it |
| DPRAM | The USB controller's dual-port RAM, holding endpoint buffers |
| HID | Human Interface Device class |
| IAD | Interface Association Descriptor: groups interfaces into one function |
| IN, OUT | Transfer direction as seen from the host: IN is device to host |
| LBA | Logical block address: a 512 byte block's number on a disk |
| LUN | Logical unit number: one disk behind a mass storage interface |
| MSC | Mass Storage Class |
| NDP | NCM Datagram Pointer: the table locating frames inside an NTB |
| NTB | NCM Transfer Block: one USB transfer carrying one or more Ethernet frames |
| PID, VID | USB product and vendor IDs |
| Residue | How much of the data the CBW announced was not moved, reported in the CSW |
| SCSI | The command set mass storage carries: INQUIRY, READ(10), WRITE(10) ... |
| Sense data | Why the last SCSI command failed: key, ASC and ASCQ, read with REQUEST SENSE |
| SIE | Serial Interface Engine: the USB controller's protocol hardware |
| SOF | Start of Frame: the host's packet marking each 1 ms frame |
| UNIT ATTENTION | Sense key telling the host the medium changed; reported once |
| VBUS | The 5 V USB supply line |

## Terminal and console

| Term | Meaning |
|---|---|
| CR, LF, NUL | Carriage return (0x0D), line feed (0x0A), null (0x00); telnet sends a bare CR as CR NUL (RFC 854) |
| DTR, DCD, DSR | Serial control lines: Data Terminal Ready (the host has the port open), Data Carrier Detect, Data Set Ready |
| ECHO, SGA | Telnet options: the side that agrees to ECHO does the echoing (RFC 857), so the device offering it stops the client's local echo; Suppress Go-Ahead lets keys go as typed (RFC 858) |
| IAC | Interpret As Command: the 0xFF byte that starts a telnet command |
| `mode character` | Telnet client command (after Ctrl-]) that sends each key as pressed |
| pty | Pseudo-terminal: the terminal an interactive SSH shell runs on at the server |
| UART | Universal asynchronous receiver-transmitter: the chip's serial port |
| WILL, WONT, DO, DONT | Telnet option negotiation verbs (RFC 854, RFC 1143) |

## SSH and cryptography

| Term | Meaning |
|---|---|
| AES, AES-CTR | Advanced Encryption Standard; counter mode makes it a stream cipher (`aes128-ctr`) |
| Bignum | Arbitrary-precision integer arithmetic: most of the work in an elliptic-curve handshake |
| Curve25519, X25519 | An elliptic curve, and key agreement on it (`curve25519-sha256`, RFC 8731) |
| CTR-DRBG | Counter-mode deterministic random bit generator: mbedTLS's, seeded from the hardware entropy source |
| ECDH | Elliptic-curve Diffie-Hellman: key agreement |
| Exchange hash | H in RFC 4253: the hash over both sides' identification, KEXINITs, keys and shared secret, which the host key signs |
| ECDSA | Elliptic Curve Digital Signature Algorithm; `ecdsa-sha2-nistp256` host keys use P-256 |
| Fingerprint | SHA-256 of a host key blob; `ssh-keygen -l` shows it in base64 |
| HMAC | Hash-based message authentication code (`hmac-sha2-256`) |
| Host key | The server's long-term key, which proves its identity on each connection |
| Login grace time | How long a connection may take to log in before the server drops it |
| mbedTLS | The cryptography and TLS library included in the Pico SDK |
| P-256, nistp256 | The NIST elliptic curve secp256r1 |
| Pty | Pseudo-terminal: what an SSH client asks for to run an interactive session |
| Rekeying | A fresh key exchange during a session; not supported by the client or the server |
| SFTP, SCP | File transfer over SSH; not supported by the client or the server |
| SHA-256 | Secure Hash Algorithm with a 256-bit output |
| Strict KEX | OpenSSH extension that resets sequence numbers at each key exchange and allows only key-exchange messages during the first: the counter to the Terrapin attack |
| SSH | Secure Shell, version 2 (RFC 4251 to 4254) |
| Trust on first use | Accepting a host key unchecked on the first connection; the client never does |

## Windows

| Term | Meaning |
|---|---|
| HKLM | `HKEY_LOCAL_MACHINE`, the machine-wide registry hive |
| ICS | Internet Connection Sharing: Windows' built-in NAT and DHCP server |
| INF | Driver installation file |
| NLA | Network Location Awareness: decides whether a network is identified, and its profile |
| WSL | Windows Subsystem for Linux |
| `osvc` | Registry value caching whether a device answered the Microsoft OS descriptor request |
| Code 28 | Device Manager error: no driver installed for the device |

## Pico and RP2040/RP2350

| Term | Meaning |
|---|---|
| E10, E15 etc. | Chip errata numbers, from each datasheet: RP2040-E15, RP2350-E10 |
| FAT12 | The FAT file system with 12-bit cluster numbers, for volumes under 4085 clusters |
| LPOSC | Low-power oscillator |
| OTP | One-time-programmable memory |
| POWMAN | RP2350 power manager |
| RISC-V | The RP2350's alternative CPU cores, built for with `-DPICO_PLATFORM=rp2350-riscv` |
| RTC | Real-time clock |
| Sector, page | Flash erase unit (4 KB) and program unit (256 bytes) |
| SDK | The Raspberry Pi Pico C/C++ SDK |
| Spin lock | Hardware lock shared by both cores; the library holds one, with interrupts masked, around cross-core ring buffer updates |
| UF2 | The drag-and-drop firmware file format used in BOOTSEL mode |
| Write-back | Holding written data in RAM and writing it to flash later |
| XIP | Execute in place: running code directly from flash |
| XOSC | Crystal oscillator |
