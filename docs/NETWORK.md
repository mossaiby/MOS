# Networking

## Stack (`kernel/net`)

```
user: socket/bind/connect/listen/accept/send/recv/sendto/recvfrom (libc), DNS resolver (libc)
syscalls (net/socket.cpp): sockets are File objects; SYS_NET_INFO / NET_CONFIG / PING
TCP (tcp.cpp)   UDP (udp.cpp)   ICMP   DHCP client (dhcp.cpp)   ICMPv6, NDP, SLAAC (ipv6.cpp)
IPv4 (routing: local subnet or default gateway; no fragmentation)   IPv6 (link-local + one SLAAC address)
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
CLOSE_WAIT, CLOSING, LAST_ACK, TIME_WAIT), MSS option, 64 KiB send and
receive buffers, receive-window flow control with window updates, zero-window
probes, RFC 6298 RTO (SRTT/RTTVAR, Karn's rule, exponential backoff, abort
after 8 retries), RFC 5681 slow start / congestion avoidance, fast retransmit
on three duplicate ACKs, go-back-N retransmission, RST handling, listen
backlog, graceful close in the background after `close()`.
Not implemented: out-of-order reassembly (segments are dropped and re-sent),
window scaling, SACK, timestamps, Nagle, urgent data.

## UDP, ICMP, DHCP, DNS

- UDP sockets with 64-datagram receive queues, connected and unconnected use.
- ICMP echo reply; `SYS_PING` sends echo requests (`ping` utility).
- DHCP DISCOVER/OFFER/REQUEST/ACK at boot (address, mask, router, DNS);
  falls back to QEMU's 10.0.2.15/24 defaults. `ifconfig dhcp` re-runs it,
  `ifconfig IP MASK GW [DNS]` sets a static configuration.
- DNS is a user-space stub resolver in libc (`gethostbyname`, `getaddrinfo`,
  `mos_dns_resolve`) for A records over UDP; `$MOS_DNS=ip[:port]` overrides
  the DHCP-provided server.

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
`fec0::2`. Not implemented: UDP and TCP over IPv6 (there are no `AF_INET6` sockets),
extension headers (such packets are dropped), fragmentation, MLD (the NICs receive all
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
There is no garbage collector: a socket sent over itself, or a cycle of sockets only
reachable through each other's queues, stays allocated until reboot.

Not implemented: passing credentials (`SO_PEERCRED`, `SCM_CREDENTIALS`),
`SOCK_SEQPACKET`, `accept4` flags.

## Socket ABI

`include/mos/net.h`: BSD-compatible `sockaddr_in` (network byte order) and
`sockaddr_un`, `AF_INET`, `AF_UNIX`, `SOCK_STREAM`, `SOCK_DGRAM`, `SOCK_NONBLOCK`,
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
host. `ptest` covers loopback ICMP/UDP/TCP (on every platform, NIC or not), Unix sockets,
`SCM_RIGHTS` and `sendmsg`/`recvmsg`, epoll, IPv6 address text forms, the link-local
and SLAAC addresses and ICMPv6 echo on every boot with a NIC.

## Limitations / plans

IPv6 sockets (UDP/TCP over IPv6, `::1`), IP fragmentation,
multiple interfaces/routes.
