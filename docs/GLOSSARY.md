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
| L2 | Layer 2, the Ethernet frame layer; a bridge joins networks here |
| LAN | Local area network |
| lwIP | Lightweight IP: the TCP/IP stack used by the examples |
| MAC | Media Access Control address: the 48-bit Ethernet hardware address |
| mDNS | Multicast DNS: resolves `name.local` without a DNS server (RFC 6762) |
| MSS | Maximum Segment Size: largest TCP payload per segment (1460 bytes here) |
| MTU | Maximum Transmission Unit: largest IP packet per frame (1500 bytes) |
| NAT | Network Address Translation: the host shares its address with the device |
| NTP, SNTP | Network Time Protocol, and its Simple subset used by the examples |
| RTT | Round-trip time |
| TCP | Transmission Control Protocol |
| UDP | User Datagram Protocol |
| VLAN | Virtual LAN |

## USB

| Term | Meaning |
|---|---|
| BOS | Binary device Object Store descriptor |
| BOOTSEL | The Pico's boot ROM mass-storage mode, entered by holding the BOOTSEL button |
| CDC | Communications Device Class |
| CDC-ACM | CDC Abstract Control Model: a USB serial port |
| CDC-ECM | CDC Ethernet Control Model: the older USB Ethernet class; Windows has no in-box driver for it |
| CDC-NCM | CDC Network Control Model: USB Ethernet with several frames per transfer |
| DPRAM | The USB controller's dual-port RAM, holding endpoint buffers |
| HID | Human Interface Device class |
| IAD | Interface Association Descriptor: groups interfaces into one function |
| IN, OUT | Transfer direction as seen from the host: IN is device to host |
| NDP | NCM Datagram Pointer: the table locating frames inside an NTB |
| NTB | NCM Transfer Block: one USB transfer carrying one or more Ethernet frames |
| PID, VID | USB product and vendor IDs |
| SIE | Serial Interface Engine: the USB controller's protocol hardware |
| VBUS | The 5 V USB supply line |

## Windows

| Term | Meaning |
|---|---|
| HKLM | `HKEY_LOCAL_MACHINE`, the machine-wide registry hive |
| ICS | Internet Connection Sharing: Windows' built-in NAT and DHCP server |
| INF | Driver installation file |
| NLA | Network Location Awareness: decides whether a network is identified, and its profile |
| `osvc` | Registry value caching whether a device answered the Microsoft OS descriptor request |
| Code 28 | Device Manager error: no driver installed for the device |

## Pico and RP2040/RP2350

| Term | Meaning |
|---|---|
| E10 etc. | RP2350 errata numbers, from the datasheet |
| LPOSC | Low-power oscillator |
| OTP | One-time-programmable memory |
| POWMAN | RP2350 power manager |
| RTC | Real-time clock |
| SDK | The Raspberry Pi Pico C/C++ SDK |
| UF2 | The drag-and-drop firmware file format used in BOOTSEL mode |
| XIP | Execute in place: running code directly from flash |
| XOSC | Crystal oscillator |
