/* Multi-call network utilities (argv[0] selects):
 *   ifconfig [dhcp | mtu N | IP NETMASK GATEWAY [DNS]]   show or configure eth0
 *   ping [-c N] HOST                             ICMP echo
 *   ping6 [-c N] IPV6-ADDRESS                    ICMPv6 echo
 *   nslookup NAME [SERVER[:PORT]]                DNS lookup
 *   nc HOST PORT        TCP client: stdin -> socket, socket -> stdout
 *   nc -l PORT          TCP server: accept one connection, echo it back (-e) or print it
 *   udpsend HOST PORT MESSAGE   send one datagram and print the reply (2 s timeout) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <mos/mos.h>

static const char* ip_str(uint32_t be) {
    struct in_addr a = {be};
    static char b[4][16];
    static int i;
    i = (i + 1) & 3;
    strcpy(b[i], inet_ntoa(a));
    return b[i];
}

static int resolve(const char* host, uint32_t* out) {
    struct hostent* he = gethostbyname(host);
    if (!he) {
        fprintf(stderr, "cannot resolve %s\n", host);
        return -1;
    }
    memcpy(out, he->h_addr_list[0], 4);
    return 0;
}

static int ifconfig(int argc, char** argv) {
    if (argc > 1) {
        mos_netcfg c;
        memset(&c, 0, sizeof c);
        if (!strcmp(argv[1], "dhcp")) {
            c.action = MOS_NETCFG_DHCP;
        } else if (!strcmp(argv[1], "mtu") && argc == 3) {
            c.action = MOS_NETCFG_MTU;
            c.mtu = (uint32_t)strtoul(argv[2], NULL, 10);
        } else if (argc >= 4) {
            c.action = MOS_NETCFG_STATIC;
            c.ip = inet_addr(argv[1]);
            c.netmask = inet_addr(argv[2]);
            c.gateway = inet_addr(argv[3]);
            c.dns = argc > 4 ? inet_addr(argv[4]) : 0;
        } else {
            fputs("usage: ifconfig [dhcp | mtu N | IP NETMASK GATEWAY [DNS]]\n", stderr);
            return 2;
        }
        if (mos_net_config(&c) < 0) { perror("ifconfig"); return 1; }
    }
    mos_netinfo i;
    if (mos_net_info(&i) < 0) { perror("ifconfig"); return 1; }
    printf("%s: %s  mtu %u (max %u)  %s\n", i.name, i.up ? "UP" : "DOWN", i.mtu, i.max_mtu,
           i.dhcp ? "(dhcp)" : "(static)");
    if (i.offloads)
        printf("    offload%s%s\n", (i.offloads & MOS_NETIF_TX_CSUM) ? " tx-csum" : "",
               (i.offloads & MOS_NETIF_RX_CSUM) ? " rx-csum" : "");
    printf("    ether %02x:%02x:%02x:%02x:%02x:%02x\n", i.mac[0], i.mac[1], i.mac[2], i.mac[3], i.mac[4], i.mac[5]);
    printf("    inet %s  netmask %s  gateway %s  dns %s\n", ip_str(i.ip), ip_str(i.netmask), ip_str(i.gateway), ip_str(i.dns));
    printf("    RX packets %lu bytes %lu dropped %lu\n", (unsigned long)i.rx_packets, (unsigned long)i.rx_bytes,
           (unsigned long)i.rx_dropped);
    printf("    TX packets %lu bytes %lu\n", (unsigned long)i.tx_packets, (unsigned long)i.tx_bytes);
    printf("    TCP connections %u\n", i.tcp_connections);
    mos_netinfo6 v6;
    if (mos_net_info6(&v6) == 0) {
        char a[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, v6.link_local, a, sizeof a);
        printf("    inet6 %s/64  scope link%s%s\n", a, (v6.flags & MOS_IN6_TENTATIVE) ? "  tentative" : "",
               (v6.flags & MOS_IN6_DUPLICATE) ? "  duplicate" : "");
        if (v6.flags & MOS_IN6_GLOBAL_OK) {
            inet_ntop(AF_INET6, v6.global, a, sizeof a);
            printf("    inet6 %s/%u  scope global (autoconf)\n", a, v6.prefix_len);
        }
        if (v6.flags & MOS_IN6_ROUTER) {
            inet_ntop(AF_INET6, v6.router, a, sizeof a);
            printf("    inet6 router %s", a);
            if (v6.flags & MOS_IN6_DNS) {
                inet_ntop(AF_INET6, v6.dns, a, sizeof a);
                printf("  dns %s", a);
            }
            printf("  mtu %u\n", v6.mtu);
        }
    }
    return 0;
}

static int ping6(int argc, char** argv) {
    int count = 4, i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "-c")) { count = atoi(argv[i + 1]); i += 2; }
    if (i >= argc) { fputs("usage: ping6 [-c N] IPV6-ADDRESS\n", stderr); return 2; }
    uint8_t a[16];
    if (inet_pton(AF_INET6, argv[i], a) != 1) {
        fprintf(stderr, "ping6: %s: not an IPv6 address\n", argv[i]);
        return 2;
    }
    char s[INET6_ADDRSTRLEN];
    inet_ntop(AF_INET6, a, s, sizeof s);
    printf("PING6 %s\n", s);
    int ok = 0;
    for (int n = 1; n <= count; n++) {
        unsigned rtt;
        /* the first echo may wait for neighbour discovery */
        if (mos_ping6(a, n, n == 1 ? 3000 : 1000, &rtt) == 0) {
            printf("reply from %s: seq=%d time=%u ms\n", s, n, rtt);
            ok++;
        } else {
            printf("seq=%d: %s\n", n, strerror(errno));
        }
        if (n < count) mos_sleep_ms(200);
    }
    printf("%d packets transmitted, %d received\n", count, ok);
    return ok ? 0 : 1;
}

static int ping(int argc, char** argv) {
    int count = 4, i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "-c")) { count = atoi(argv[i + 1]); i += 2; }
    if (i >= argc) { fputs("usage: ping [-c N] HOST\n", stderr); return 2; }
    uint32_t ip;
    if (resolve(argv[i], &ip)) return 1;
    printf("PING %s (%s)\n", argv[i], ip_str(ip));
    int ok = 0;
    for (int s = 1; s <= count; s++) {
        unsigned rtt;
        if (mos_ping(ip, s, 1000, &rtt) == 0) {
            printf("reply from %s: seq=%d time=%u ms\n", ip_str(ip), s, rtt);
            ok++;
        } else {
            printf("seq=%d: %s\n", s, strerror(errno));
        }
        if (s < count) mos_sleep_ms(200);
    }
    printf("%d packets transmitted, %d received\n", count, ok);
    return ok ? 0 : 1;
}

static int nslookup(int argc, char** argv) {
    if (argc < 2) { fputs("usage: nslookup NAME [SERVER[:PORT]]\n", stderr); return 2; }
    if (argc > 2) setenv("MOS_DNS", argv[2], 1);
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(argv[1], 0, &hints, &res)) { printf("%s: not found\n", argv[1]); return 1; }
    printf("Name: %s\n", argv[1]);
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {   /* A records, then AAAA */
        char b[INET6_ADDRSTRLEN];
        const void* a = ai->ai_family == AF_INET6 ? (const void*)&((struct sockaddr_in6*)ai->ai_addr)->sin6_addr
                                                  : (const void*)&((struct sockaddr_in*)ai->ai_addr)->sin_addr;
        printf("Address: %s\n", inet_ntop(ai->ai_family, a, b, sizeof b) ? b : "?");
    }
    freeaddrinfo(res);
    return 0;
}

/* stdin -> socket and socket -> stdout until the peer closes. The socket is non-blocking:
 * waiting in send() while the peer waits for us to read its reply would deadlock. */
static void relay(int sock) {
    char in[2048], out[2048];
    size_t len = 0, off = 0; /* stdin data not sent yet: out[off..len) */
    int eof = 0;
    fcntl(sock, F_SETFL, O_NONBLOCK);
    for (;;) {
        int pending = off < len;
        struct pollfd p[2] = {{eof || pending ? -1 : 0, POLLIN, 0}, {sock, (short)(POLLIN | (pending ? POLLOUT : 0)), 0}};
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            return;
        }
        if (p[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = recv(sock, in, sizeof in, 0);
            if (n > 0) write(1, in, (size_t)n);
            else if (n == 0 || errno != EAGAIN) return;
        }
        if (p[0].revents) {
            ssize_t n = read(0, out, sizeof out);
            off = 0;
            len = n > 0 ? (size_t)n : 0;
            if (n <= 0) {
                eof = 1;
                shutdown(sock, SHUT_WR);
            }
        }
        if (off < len) {
            ssize_t n = send(sock, out + off, len - off, 0);
            if (n > 0) off += (size_t)n;
            else if (n < 0 && errno != EAGAIN) return;
        }
    }
}

static int nc(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[1], "-l")) {
        int echo = argc > 3 && !strcmp(argv[3], "-e");
        int ls = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons((uint16_t)atoi(argv[2]));
        if (bind(ls, (struct sockaddr*)&a, sizeof a) < 0 || listen(ls, 4) < 0) { perror("nc"); return 1; }
        fprintf(stderr, "listening on port %s\n", argv[2]);
        struct sockaddr_in peer;
        socklen_t pl;
        int c = accept(ls, (struct sockaddr*)&peer, &pl);
        if (c < 0) { perror("accept"); return 1; }
        fprintf(stderr, "connection from %s:%u\n", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
        char buf[2048];
        ssize_t n;
        long total = 0;
        while ((n = recv(c, buf, sizeof buf, 0)) > 0) {
            total += n;
            if (echo) send(c, buf, (size_t)n, 0);
            else write(1, buf, (size_t)n);
        }
        fprintf(stderr, "connection closed (%ld bytes)\n", total);
        close(c);
        close(ls);
        return 0;
    }
    if (argc < 3) { fputs("usage: nc HOST PORT | nc -l PORT [-e]\n", stderr); return 2; }
    uint32_t ip;
    if (resolve(argv[1], &ip)) return 1;
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)atoi(argv[2]));
    a.sin_addr.s_addr = ip;
    if (connect(sock, (struct sockaddr*)&a, sizeof a) < 0) { perror("connect"); return 1; }
    relay(sock);
    close(sock);
    return 0;
}

static int udpsend(int argc, char** argv) {
    if (argc < 4) { fputs("usage: udpsend HOST PORT MESSAGE\n", stderr); return 2; }
    uint32_t ip;
    if (resolve(argv[1], &ip)) return 1;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)atoi(argv[2]));
    a.sin_addr.s_addr = ip;
    if (sendto(s, argv[3], strlen(argv[3]), 0, (struct sockaddr*)&a, sizeof a) < 0) { perror("sendto"); return 1; }
    char buf[1500];
    struct sockaddr_in from;
    ssize_t n = mos_recvfrom_timeout(s, buf, sizeof buf - 1, (struct sockaddr*)&from, 2000);
    if (n < 0) { perror("recv"); return 1; }
    buf[n] = 0;
    printf("reply from %s:%u: %s\n", inet_ntoa(from.sin_addr), ntohs(from.sin_port), buf);
    close(s);
    return 0;
}

int main(int argc, char** argv) {
    const char* n = strrchr(argv[0], '/');
    n = n ? n + 1 : argv[0];
    if (!strcmp(n, "netutils") && argc > 1) { argv++; argc--; n = argv[0]; }
    if (!strcmp(n, "ifconfig")) return ifconfig(argc, argv);
    if (!strcmp(n, "ping")) return ping(argc, argv);
    if (!strcmp(n, "ping6")) return ping6(argc, argv);
    if (!strcmp(n, "nslookup")) return nslookup(argc, argv);
    if (!strcmp(n, "nc")) return nc(argc, argv);
    if (!strcmp(n, "udpsend")) return udpsend(argc, argv);
    fprintf(stderr, "netutils: unknown tool '%s'\n", n);
    return 2;
}
