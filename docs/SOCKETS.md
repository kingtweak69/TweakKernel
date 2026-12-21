# Sockets: TCP and UDP for any TweakOS program (0.20.1, UDP 0.21)

The network service (`net service`) owns the network chip and the TCP/IP
stack. Other programs reach the network through it: the service creates a
named section, `net.sockets` (6.1 MiB), holding 64 socket slots. A program
claims a slot, writes a request, and moves bytes through two rings; the
service runs the connection. Rust programs use `tweak_rt::sock`
(`TcpStream::connect`, `UdpSocket::bind`, `resolve`); TweakWin's Winsock speaks the same
layout from C. `nc HOST PORT [TEXT]` is a small example.

All fields are little-endian u32, accessed atomically. Offsets:

| Section header | |
|---|---|
| 0 | magic `TWSK` |
| 4 | version (1) |
| 8 | slots (64; 24 before UDP: read this, don't assume it) |
| 12 | slot size (98816) |
| 16 | beat: bumped by the service on every pass |
| 20 / 24 / 28 | this machine's IPv4 address, gateway, DNS server (network order in memory; 0: none) |
| 32 | the network's prefix length |

Slot *i* starts at 4096 + *i* × 98816:

| Offset | Field |
|---|---|
| 0 | state: 0 free, 1 claimed, 2 request, 3 busy, 4 open, 5 done, 6 failed, 7 closing |
| 4 | op: 1 connect, 2 resolve, 3 UDP socket |
| 12 | port |
| 16 | IPv4 address, network order in bytes 16..20 (filled by the service) |
| 20 | flags: 1 the peer finished sending, 2 the client finished sending |
| 24 / 28 | receive ring head (service) / tail (client) |
| 32 / 36 | send ring head (client) / tail (service) |
| 40 | owner process id |
| 44 | host name length (at most 255) |
| 64 | host name (a name, or a dotted IPv4 address) |
| 320 | error message, NUL-padded (127 bytes) |
| 512 | receive ring, 64 KiB |
| 66048 | send ring, 32 KiB |

Ring positions count bytes and wrap at 2^32; data is at position mod size.

A request: compare-and-swap the state free → claimed, fill the fields,
then set request. The service sets busy, then open (connect) or done
(resolve), or failed with a message. To let go, the client sets closing;
the service closes the connection politely and frees the slot.

A program using sockets keeps a named mutex `net.sockowner.<pid>` open for
its whole life. When the name is gone (it exited or crashed), the service
frees its slots within a second. If the section does not exist, the client
starts `net service` and waits for it.

## UDP

Op 3 makes a UDP socket. The port field is the local port to use, or 0 for
any free one; the service writes the real port there, and this machine's
address at 16, then sets open (or failed: the port is taken). The host name
is ignored but must not be empty.

Both rings then hold datagrams: a 12-byte header (data length, IPv4 address,
port, all u32) and the data, padded to 4 bytes. In the send ring the address
is where it goes, in the receive ring where it came from. A datagram carries
at most 1472 bytes (one Ethernet frame; there are no IP fragments). The
writer moves the head only once the whole datagram is in. When the receive
ring is full, new datagrams are dropped, as UDP allows.

Datagrams to 127.x.x.x or to this machine's own address go straight to the
UDP socket here that has the port.
