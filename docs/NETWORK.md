# Networking

## Stack (`kernel/net`)

```
user: socket/bind/connect/listen/accept/send/recv/sendto/recvfrom (libc), DNS resolver (libc)
syscalls (net/socket.cpp): sockets are File objects; SYS_NET_INFO / NET_CONFIG / PING
TCP (tcp.cpp)   UDP (udp.cpp)   ICMP   DHCP client (dhcp.cpp)   ICMPv6, NDP, SLAAC (ipv6.cpp)
IPv4 (routing: local subnet or default gateway)   IPv6 (link-local + one SLAAC address)
fragmentation and reassembly of both (frag.cpp)
ARP (cache, request retries, per-entry queue of pending packets)    neighbour cache
Ethernet  ← net::NetIf ← e1000, e1000e, virtio-net drivers;  lo (loopback, no driver)
Unix domain sockets (unix.cpp) live beside the stack and never touch a NIC.
```

Concurrency: one sleeping mutex (`net::g_lock`) protects all protocol state.
The NIC interrupt only copies frames into a receive queue; the `net` kernel
thread processes them and runs timers every 50 ms. Blocking socket calls wait
on per-socket condition variables tied to the mutex.

## Loopback

`lo` is always present, also on machines without a network card (the `net` thread
starts anyway and logs "no network interface (loopback only)"). `127.0.0.1` and the
machine's own addresses route to it: `ip_send` hands the packet to `lo`, whose transmit
feeds it straight back into the receive path, so UDP, TCP and ICMP echo between local
sockets take the same code as remote traffic. A socket that sends to a local address
without a bound address gets 127.0.0.1 (or the interface address it targeted) as its
source.

## TCP

RFC 793 state machine (LISTEN, SYN_SENT, SYN_RCVD, ESTABLISHED, FIN_WAIT_1/2,
CLOSE_WAIT, CLOSING, LAST_ACK, TIME_WAIT), MSS option, 256 KiB send and
receive buffers, receive-window flow control with window updates, zero-window
probes, RFC 6298 RTO (SRTT/RTTVAR, Karn's rule, exponential backoff, abort
after 8 retries), RFC 5681 slow start / congestion avoidance, fast retransmit
on three duplicate ACKs, go-back-N retransmission, RST handling, listen
backlog, graceful close in the background after `close()`.
Segments that arrive ahead of a gap are kept: their bytes go straight to their place in
the receive ring and up to 8 ranges beyond `rcv_nxt` are remembered (overlapping or
touching ranges merge); when the gap fills, `rcv_nxt` jumps over everything that is now
contiguous. A FIN that arrives early waits until the data before it is in. Duplicate ACKs
for the gap make the peer fast-retransmit it.
Window scaling (RFC 7323) and selective acknowledgements (RFC 2018) are offered in every
SYN and used when the peer offers them too: our window is shifted by 3 (the 256 KiB buffer
fits the 16-bit field), the peer's by what it asked for, up to 14. A SYN's own window is
never scaled. While ranges wait out of order, each ACK lists up to four of them as SACK
blocks, the one the latest segment joined first. As the sender, TCP keeps a scoreboard of
up to 8 ranges the peer reported; three duplicate ACKs start fast recovery (RFC 6675 in
outline): it remembers the highest sequence sent, and every further duplicate or partial
ACK resends one segment of the lowest hole the peer has not reported, never data the peer
holds. Recovery ends when everything up to the remembered sequence is acknowledged; a
retransmission timeout forgets the scoreboard (the peer may have dropped what it reported)
and goes back to `snd_una`. Without SACK, recovery resends the segment at `snd_una` once
per partial ACK (NewReno).
`connect` on a non-blocking socket returns `EINPROGRESS`; the socket becomes writable
(`POLLOUT`, `EPOLLOUT`) when the handshake completes, or reports `POLLERR`/`POLLHUP` when
it fails, and `SO_ERROR` then gives the error (`ECONNREFUSED`, `ETIMEDOUT`). Calling
`connect` again meanwhile gives `EALREADY`, afterwards 0 or the error.
Not implemented: Nagle, urgent data, SACK-based pipe accounting (new data waits
for the congestion window during recovery).

## Fragmentation (`kernel/net/frag.cpp`)

An IPv4 datagram larger than the interface MTU is sent as fragments of at most
`MTU - 20` bytes (a multiple of 8), sharing one identification; a datagram that fits goes
with Don't Fragment set. IPv6 does the same with a Fragment extension header (next header
44, 32-bit identification) below the path MTU (the link MTU from the router advertisement;
1500 on `lo`). The largest datagram is 65535 bytes of IP packet, so UDP carries up to
65507 bytes over IPv4 and 65527 over IPv6 (more: `EMSGSIZE`). Each fragment goes through
ARP or neighbour discovery on its own; the pending queues hold 48 packets so a whole
datagram can wait for one resolution.

Received fragments of both families share a reassembler: 8 datagrams at a time, keyed by
source, destination, identification and protocol, each with a 64 KiB buffer and a bitmap
of 8-byte blocks. A fragment that overlaps one already held drops the whole datagram
(RFC 5722), a datagram not complete after 30 seconds is discarded, and when all 8 slots
are busy the oldest gives way. The whole datagram then goes through IPv4 or IPv6 input
again as if it had arrived in one piece. TCP never fragments: its MSS comes from the
unfragmented room (`ip_mtu_payload`).

**Path MTU.** Segments go with "don't fragment"; an ICMP "fragmentation needed" or ICMPv6
"packet too big" that names a sequence number in flight lowers the MSS, records the MTU in
a 16-entry cache (10 minutes) and resends at once. Without ICMP, packetization-layer
discovery (RFC 4821) takes over: a second retransmission timeout in a row halves the MSS
(not below 536 bytes, or 1220 over IPv6), as a path that drops large packets silently would
need. While the MSS is below what the peer's MSS option and the link allow, TCP searches
for a larger one, 10 minutes after it was lowered: one segment at a time is sent larger, as
a probe that is never fragmented, first at the largest size, then halfway between the
largest size that got through and the smallest that did not. An acknowledged probe raises
the MSS and the cache entry (or removes it); a lost probe (a timeout, three duplicate ACKs
at its start or an ICMP "too big" for it) is resent in normal segments without reducing
the congestion window. The search ends when the two sizes are less than 32 bytes apart.

## UDP, ICMP, DHCP, DNS

- UDP sockets with 64-datagram receive queues, connected and unconnected use.
- ICMP echo reply; `SYS_PING` sends echo requests (`ping` utility).
- DHCP DISCOVER/OFFER/REQUEST/ACK at boot (address, mask, router, DNS);
  falls back to QEMU's 10.0.2.15/24 defaults. `ifconfig dhcp` re-runs it,
  `ifconfig IP MASK GW [DNS]` sets a static configuration.
- DNS is a user-space stub resolver in libc (`gethostbyname`, `getaddrinfo`,
  `mos_dns_resolve`, `mos_dns_query`) for A and AAAA records over UDP.
  `getaddrinfo` with `AF_UNSPEC` returns every address of the name, IPv4 first, then
  IPv6; `AF_INET6` asks for AAAA records and falls back to the A records as IPv4-mapped
  addresses. The server is `$MOS_DNS` (`a.b.c.d[:port]`, an IPv6 address or
  `[v6]:port`), else the DHCP-provided one, else one a router advertised (RDNSS).

## IPv6 (`kernel/net/ipv6.cpp`)

Basic IPv6 on the default interface: once the link is up MOS forms a link-local
address from the MAC (modified EUI-64) and checks it with duplicate address
detection, solicits a router, and from a router advertisement takes the default
router, an address for each autonomous /64 prefix (SLAAC, again checked with DAD; one
global address at a time), the link MTU and a DNS server (RDNSS). Neighbour discovery
answers solicitations for its addresses, resolves next hops through a 16-entry
neighbour cache (packets wait while a solicitation is outstanding, three tries) and
learns routers and neighbours from their options. ICMPv6 echo requests are answered;
`SYS_PING6` (`ping6` utility) sends them. `SYS_NET_INFO6` reports the addresses,
router, DNS server and DAD state; `ifconfig` prints them. libc's `inet_pton` and
`inet_ntop` handle `AF_INET6` text (RFC 4291 input, RFC 5952 output).

On QEMU's user network the router advertises `fec0::/64`; its host answers echo at
`fec0::2`.

**Extension headers** (RFC 8200 section 4). A received packet's chain is walked before the
Fragment header or the upper layer: Hop-by-Hop Options (only right after the IPv6 header),
Destination Options and Routing headers, in any order and number (up to 16). Pad1, PadN
and options whose type starts with the bits 00 are skipped; 01 drops the packet, 10 drops
it with an ICMPv6 Parameter Problem (code 2, pointing at the option), 11 the same unless
the destination is multicast. A Routing header with segments left gets code 0 (this host
forwards nothing; with none left it is ignored), an unknown next header (AH and ESP
included) code 1, and No Next Header ends the packet quietly. After reassembly the
fragmentable part is walked again. ICMPv6 errors carry as much of the packet as fits in
1280 bytes, are rate-limited (10 at once, one more per 100 ms) and never sent about a
multicast or unspecified source. A Packet Too Big quoting a packet with extension headers
still finds its TCP segment. Only the Fragment header is ever sent.

**Sockets.** UDP and TCP run over both protocols: the transport code keeps addresses
in one 16-byte form (`net::Addr`, IPv4 stored IPv4-mapped) and computes the pseudo-header
checksum of either family; `ip_send_any` picks IPv4 or IPv6 for the destination. `AF_INET6`
sockets take `sockaddr_in6`; `::1` goes through the loopback interface (`lo` accepts it
only from itself; `::1` arriving on a NIC is dropped), any other destination through the
default interface with the link-local or SLAAC address as source. TCP advertises an MSS
of the path MTU minus 60 (IPv6) or 40 (IPv4). A UDP datagram over IPv6 must carry a
checksum (zero: dropped). An `AF_INET6` socket is dual-stack unless `IPV6_V6ONLY` is set:
it sends to and accepts IPv4 peers, which it reports as `::ffff:a.b.c.d`; a TCP listener
on `::` accepts both families, an `AF_INET` one only IPv4. Not implemented:
AH and ESP, MLD (the NICs receive all
multicast instead of joining groups), DHCPv6, privacy addresses, neighbour
unreachability detection and address lifetimes (an address stays until a router
withdraws its prefix).

## Unix domain sockets (`kernel/net/unix.cpp`)

`AF_UNIX` `SOCK_STREAM` and `SOCK_DGRAM` sockets: `socketpair`, `bind`, `listen`,
`connect`, `accept`, `send`/`recv`, `sendto`/`recvfrom`, `shutdown`, `getsockname`,
`getpeername`, `poll`/`epoll`. A stream socket buffers 64 KiB per direction; datagrams
up to 64 KiB queue 64 deep and keep their boundaries. Writing to a stream whose peer
has gone gives `EPIPE` and SIGPIPE (unless `MSG_NOSIGNAL`). Path names (made absolute
against the working directory) and Linux-style abstract names (leading NUL byte) are
kept in a kernel table, not in the file system: no socket file appears, permissions
are not checked, and a name is released when its socket closes, so a server can bind
the same path again at once.

`sendmsg`/`recvmsg` gather and scatter up to 64 buffers on every socket type (an
address in `msg_name` works on UDP and Unix datagram sockets). On Unix sockets a
`SOL_SOCKET`/`SCM_RIGHTS` control message passes up to 16 descriptors per message
(more: `ETOOMANYREFS`; a bad one: `EBADF`; any other socket type: `EINVAL`). The
sender's open files travel with the data: on a stream socket they attach to the first
byte of the message and a read never crosses into the next message that carries
descriptors, so they arrive with exactly the bytes they were sent with. The receiver
gets new descriptors (close-on-exec with `MSG_CMSG_CLOEXEC`); without room in
`msg_control` the extras are closed and `MSG_CTRUNC` is set, and a plain `read`/`recv`
closes them all. Descriptors still queued when a socket closes are closed with it.

**Garbage collection.** A socket sent over itself, or sockets queued only on each other,
would keep each other open forever. When a reference to a Unix socket is dropped while
others remain (a `close` of one descriptor), the net thread runs a collector: it counts how
often each socket sits in some queue, takes as candidates those whose every reference is
such a queued message, keeps any candidate also queued outside the candidates and
whatever its queue reaches, and releases the descriptors queued on the rest, which then
close. A connection not yet accepted counts as reachable.

**Credentials.** `getsockopt(SOL_SOCKET, SO_PEERCRED)` returns the peer's pid and
effective uid/gid (`struct ucred`) as they were when the connection was made: the
listener's at `listen`, the connector's at `connect`, the creator's for both ends of a
`socketpair`; `{0, -1, -1}` on an unconnected socket.

`SCM_CREDENTIALS` carries them with each message instead. Every message records its
sender's pid, effective uid and effective gid, or the values the sender put in its own
`SOL_SOCKET`/`SCM_CREDENTIALS` record. Such a record may name only the sender's pid and
one of its real, effective or saved ids (root may name any); otherwise `sendmsg` fails
with `EPERM`. A receiver that set `SO_PASSCRED` (an accepted socket inherits it from the
listener) gets them as an `SCM_CREDENTIALS` control message, placed before any
`SCM_RIGHTS`. A stream read stops where the sender changes, so the bytes of one read always
come from one sender. Without room for the record `MSG_CTRUNC` is set.

Not implemented: `SOCK_SEQPACKET`, `accept4` flags.

## Socket options

`setsockopt`/`getsockopt` (`SYS_SETSOCKOPT` 120, `SYS_GETSOCKOPT` 121) on every socket.
Get: `SO_TYPE`, `SO_DOMAIN`, `SO_ACCEPTCONN`, `SO_ERROR` (pending TCP error as a
positive errno), `SO_PEERCRED` and `SO_PASSCRED` (Unix only), `IPV6_V6ONLY`. Set:
`SO_PASSCRED` on Unix sockets, `IPV6_V6ONLY` on `AF_INET6` sockets before
`listen`/`connect`. Accepted without effect: `SO_REUSEADDR`,
`SO_KEEPALIVE`, `SO_SNDBUF`, `SO_RCVBUF`, `SO_RCVTIMEO`, `SO_SNDTIMEO` and `TCP_NODELAY`
(ports are reusable at once, buffers are fixed, segments go out at once). Anything else:
`ENOPROTOOPT`.

## Socket ABI

`include/mos/net.h`: BSD-compatible `sockaddr_in` (network byte order),
`sockaddr_in6` and `sockaddr_un`, `AF_INET`, `AF_INET6`, `AF_UNIX`, `SOCK_STREAM`, `SOCK_DGRAM`, `SOCK_NONBLOCK`,
`MSG_DONTWAIT`, `MSG_PEEK`, `MSG_NOSIGNAL`, `MSG_TRUNC`, `MSG_CTRUNC`, `MSG_CMSG_CLOEXEC`;
`mos_msghdr`/`mos_cmsghdr`/`mos_iovec` match the Linux x86-64 and AArch64 layouts of
`struct msghdr`, `struct cmsghdr` and `struct iovec` (`CMSG_*` macros in `<sys/socket.h>`). `bind`, `connect` and `sendto` pass the
address length; `accept` and `recvfrom` honour the caller's address capacity. Sockets are file descriptors: `read`/`write`/`close` work.

## Utilities and examples

`ifconfig`, `ping`, `ping6`, `nslookup`, `nc` (client, and `nc -l PORT [-e]` server),
`udpsend`; SDK examples `tcp_client`, `udp_echo`.

## Testing

The test runner starts a TCP echo server, a UDP echo server and a DNS
responder on the host and drives MOS through its shell: DHCP lease, ping to
the gateway, DNS lookup, TCP and UDP exchanges, a byte-identical bulk TCP
transfer of `/bin/sh`, the SDK examples, and an inbound connection from the
host to `nc -l 7 -e` through a QEMU port forward, then `ping6` to the router's
host, and an AAAA lookup. `ptest` covers loopback ICMP/UDP/TCP (on every platform, NIC or not), Unix sockets,
`SCM_RIGHTS` and `sendmsg`/`recvmsg`, epoll, IPv6 address text forms, the link-local
and SLAAC addresses and ICMPv6 echo on every boot with a NIC, and on every boot UDP and TCP
over `::1`, a dual-stack listener reached by an IPv4 client, `IPV6_V6ONLY`, the socket
options, `SO_PEERCRED`, numeric IPv6 `getaddrinfo` and the collector freeing socket cycles
(and leaving a reachable in-flight socket alone), fragmented and largest UDP datagrams over
both loopbacks with `EMSGSIZE` one byte beyond, and non-blocking `connect` (`EINPROGRESS`,
`poll` and `epoll`, `SO_ERROR`, refused). Kernel tests feed the reassembler fragments out of
order, overlapping and malformed, and feed a TCP connection segments out of order with an
early FIN. `net_tx_checksum_offload` sends through fake interfaces with and without
`NETIF_TX_CSUM`: offsets passed to the hardware path, checksums finished on every other path,
fragments never offloaded, and 0xFFFF for a zero UDP checksum. On the 82574L,
`e1000e_offload_and_jumbo_frames` sets a 9000-byte MTU, sends 9014-byte UDP and TCP frames
to its own address in MAC loopback with the checksum left to the card, and checks that the card
filled in a checksum that it also accepts on receive.

## Link MTU and checksum offload

Every `NetIf` has an MTU (1500 by default) and the largest it takes (`max_mtu`).
`ifconfig mtu N` (`SYS_NET_CONFIG`, `MOS_NETCFG_MTU`, needs `CAP_NET_ADMIN`) sets it from
1280 up to that limit. The driver applies its part first (the e1000e enables long-packet
reception and sets new flow-control thresholds). IPv4 and IPv6 size their packets and the
TCP MSS from the outgoing interface's MTU. Frames above 1536 bytes go to a pool of 32
receive buffers, allocated by the first MTU above 1500.

A driver with `NETIF_TX_CSUM` provides `transmit_csum(frame, css, cso)`. TCP and UDP ask
`tx_csum_offload` whether the packet leaves unfragmented through such an interface. If it
does, they put only the folded pseudo-header sum in the checksum field and set
`g_tx_csum_proto` around the send. `eth_send` gives the frame to `transmit_csum`, with the
offsets of the TCP/UDP header and its checksum field. Any other path (a packet queued
behind ARP or neighbour discovery, a fragment, or an interface without the feature)
finishes the checksum in software, so the request is only a hint. The e1000e loads a TCP/IP
context descriptor (cached while the offsets stay the same). The hardware writes 0xFFFF in
place of a zero UDP checksum.

A driver with `NETIF_RX_CSUM` passes `csum_ok` to `receive()` when the hardware checked a
TCP or UDP checksum and found it right (the 82574L's TCPCS/UDPCS bits with no TCPE/IPE
error, and IXSM clear). TCP and UDP then skip their own check. Reassembled packets are always
checked in software. The loopback interface does both: local traffic is never checksummed.
There is no segmentation offload (TSO).

## Limitations / plans

IPsec (AH, ESP), multiple interfaces/routes.
