# Generic Ethernet bridge

Any core can reach the network through Main without a core-specific Main
change. The core declares a frame ring in DDR3; Main finds it, opens the
interface the ring header names, and moves whole Ethernet frames between the
ring and Linux. Main checks no core name to enable it.

Code: `support/net/generic_net.cpp`. Host test: `support/net/test/`.

## Window

64 KB at ARM physical 0x30400000 (DDRAM word address 0x06080000, the
`DDRAM_ADDR` value a core drives is the byte address / 8 with bits 31:29
dropped). The ring uses 0x30400000-0x30408FFF.

This is the PPCE ring of `support/mac/mac_eth.cpp` (MacPPC7300) and of the
C900 `c900-net` branch (magic 'C9EN'), byte for byte. A core using those
layouts switches to the generic path by adding words 6-7 below. A core that
uses the generic bridge must not use 0x30400000-0x3040FFFF for anything
else. 0x30500000 is taken by another ring and is not part of this window.

## Layout

64-bit little-endian words; byte i of a word sits in bits 8i+7:8i, so a frame
byte n is at window byte offset slot + 8 + n.

| word | writer | content |
|---|---|---|
| 0 | core | bits 7:0 epoch, new at each core start; bits 63:32 free for the core (C900 'C9EN', Mac 'PPCE') |
| 1 | core | tx_wr: frames put in the TX ring (32 bits) |
| 2 | Main | tx_rd: TX frames taken |
| 3 | Main | rx_wr: frames put in the RX ring |
| 4 | core | rx_rd: RX frames taken |
| 5 | Main | MAC in use: bytes 0-5 in bits 47:0, bit 63 valid |
| 6 | core | configuration word, below |
| 7 | core | magic 'MSTRNET1' (0x3154454E5254534D: the bytes "MSTRNET1" in memory order) |
| 8-15 | Main | IP configuration (64 bytes), only when requested; word 8 bit 63 valid |
| 0x200 + 0x100 n | core | TX slot n = tx count mod slots: word 0 length in bytes (bits 15:0), then the frame |
| 0xA00 + 0x100 n | Main | RX slot n, likewise |

Word 6:

| bits | field |
|---|---|
| 7:0 | version, 1 |
| 10:8 | log2 of the slot count per direction: 0-3 (1, 2, 4 or 8 slots) |
| 11 | request the IP configuration in words 8-15 |
| 14:12 | interface: 0 none, 1 eth0, 2 eth1, 3 wlan0, 4 tap0, 5 macvlan on eth0 |
| 15 | bits 63:16 hold the guest MAC |
| 63:16 | guest MAC, byte 0 in bits 23:16 (memory bytes 2-7) |

Interface codes 1-4 are the PPCE OSD values (status bits [19:17]), so a core
can copy its OSD field into bits 14:12 unchanged. A core typically fills the
interface from its OSD and the MAC from its NVRAM, PROM or a constant.

Frames carry no FCS in either direction. Lengths are 14-1536 bytes; Main
skips a TX slot outside that range and drops longer received frames.

## Protocol

Core:
1. At start: words 1-4 to 0, then word 0 with the next epoch.
2. Write word 6, then word 7. Rewrite words 6 and 7 at least every 250 ms
   for as long as the bridge should run (a heartbeat; see "Stale magic").
   Writing a new word 6 changes the interface or MAC; Main reopens.
3. TX: if tx_wr - tx_rd < slots, write the frame into slot tx_wr mod slots,
   then its length word, then tx_wr + 1.
4. RX: while rx_rd != rx_wr, read slot rx_rd mod slots, then write rx_rd + 1.
5. To stop: write 0 to word 7 and stop the heartbeat.

Main, each pass of its poll loop (`user_io_poll`, every core):
- The first pass after Main starts clears word 7 if it holds the magic.
- While the bridge is down it reads word 7 once per 100 ms and does nothing
  else unless it holds the magic. It never writes the window while the magic
  is absent.
- With the magic and a valid word 6 (version 1, interface 1-5), it opens the
  interface, writes word 5, writes words 8-15 if bit 11 asks, and resyncs.
  A failed open is retried once a second.
- While up it reads word 7 every pass; the magic gone closes the link.
- Resync, on a new epoch or counters more than a ring apart: tx_rd =
  word 2 if tx_wr - word 2 <= slots, else tx_wr; rx_wr = word 4 (the RX
  ring is empty). This also recovers a Main restart under a running core.
- Each pass sends every posted TX frame and fills free RX slots from the
  interface, then writes word 2 and word 3.

## Interfaces

| code | Main opens | notes |
|---|---|---|
| eth0, eth1 | AF_PACKET, promiscuous, BPF filter on the guest MAC plus group addresses | GRO/LRO/TSO turned off while open |
| wlan0 | the same on wlan0 | a Wi-Fi station only receives for its own MAC: without a core MAC, Main uses wlan0's |
| tap0 | `/dev/net/tun`, interface tap0 raised | host routing, NAT or a bridge is the user's job |
| macvlan | child `gnet0` on eth0 with the guest MAC | eth0 must be wired |

Without a core MAC (bit 15 clear) Main uses 02:4D followed by bytes 2-5 of
eth0's address (wlan0's if eth0 has none), except in wlan0 mode as above.

## IP configuration

With word 6 bit 11 set, Main writes words 8-15 from the MiSTer.ini keys
`net_ip=a.b.c.d[/len]`, `net_gw`, `net_server`, `net_bootfile` (per-core
sections apply), word 8 last. The block is the C900 one, network byte order:

| bytes | field |
|---|---|
| 0-3 | 'C9IP' |
| 4-5 | version, 1 |
| 6 | 0 |
| 7 | bit 7 valid, bit 0 static address given, bit 1 use BOOTP |
| 8-11, 12-15 | IP, netmask |
| 16-19, 20-23 | gateway, server |
| 24-63 | boot file, NUL-terminated |

## Stale magic

DDR3 survives a core load. Main restarts at each core load and clears word 7
on its first pass, so a core that does not use the bridge never inherits a
ring. A generic core's reset is released before that pass, which may clear
the declaration the core just wrote; the heartbeat restores it within 250 ms.

## Named bridges

The Minimig A2065, NeXT, Sun, HP9000, RS/6000, SGI, Alpha, XL1200, 3B1 and
Mac bridges are unchanged and keep their own windows and name checks. They
share Main's one `ethernet_*` socket, so only one bridge can run; none of
them writes word 7, so the generic bridge stays down under them. When a
core also has a name-gated ring bridge (`is_mac_ring_eth()`), that bridge
owns the window and the generic one stays off.

## Adopting it

- MacPPC7300 / C900: write word 6 (interface from the OSD field, the MAC,
  bit 11 for the C900) and word 7 with the heartbeat; then drop the core-name
  gate from `is_mac_ring_eth()`. The ring, counters, MAC word and IP block
  are unchanged.
- New cores: `vxt_netring.v` in the VXT2000 core is a standalone
  byte-stream-to-ring bridge on a DDRAM port.
