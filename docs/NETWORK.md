# Networking

## Stack (`kernel/net`)

```
user: socket/bind/connect/listen/accept/send/recv/sendto/recvfrom (libc), DNS resolver (libc)
syscalls (net/socket.cpp): sockets are File objects; SYS_NET_INFO / NET_CONFIG / PING
TCP (tcp.cpp)   UDP (udp.cpp)   ICMP   DHCP client (dhcp.cpp)
IPv4 (routing: local subnet or default gateway; no fragmentation)
ARP (cache, request retries, per-entry queue of pending packets)
Ethernet  ← net::NetIf ← e1000 driver (drivers/e1000.cpp)
```

Concurrency: one sleeping mutex (`net::g_lock`) protects all protocol state.
The NIC interrupt only copies frames into a receive queue; the `net` kernel
thread processes them and runs timers every 50 ms. Blocking socket calls wait
on per-socket condition variables tied to the mutex.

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

## Socket ABI

`include/mos/net.h`: BSD-compatible `sockaddr_in` (network byte order),
`AF_INET`, `SOCK_STREAM`, `SOCK_DGRAM`, `SOCK_NONBLOCK`, `MSG_DONTWAIT`,
`MSG_PEEK`. Sockets are file descriptors: `read`/`write`/`close` work.

## Utilities and examples

`ifconfig`, `ping`, `nslookup`, `nc` (client, and `nc -l PORT [-e]` server),
`udpsend`; SDK examples `tcp_client`, `udp_echo`.

## Testing

The test runner starts a TCP echo server, a UDP echo server and a DNS
responder on the host and drives MOS through its shell: DHCP lease, ping to
the gateway, DNS lookup, TCP and UDP exchanges, a byte-identical bulk TCP
transfer of `/bin/sh`, the SDK examples, and an inbound connection from the
host to `nc -l 7 -e` through a QEMU port forward.

## Limitations / plans

Loopback interface, IPv6, IP fragmentation, multiple interfaces/routes,
`select`/`poll`, VirtIO-net.
