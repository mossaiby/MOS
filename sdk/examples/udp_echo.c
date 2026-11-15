/* UDP communication: an echo server, or a client that sends a datagram and waits for the echo.
 *   udp_echo server PORT
 *   udp_echo client HOST PORT MESSAGE */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

int main(int argc, char** argv) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    if (argc >= 3 && !strcmp(argv[1], "server")) {
        a.sin_port = htons((unsigned short)atoi(argv[2]));
        if (bind(s, (struct sockaddr*)&a, sizeof a) < 0) { perror("bind"); return 1; }
        printf("udp echo server on port %s\n", argv[2]);
        for (;;) {
            char buf[1500];
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            ssize_t n = recvfrom(s, buf, sizeof buf, 0, (struct sockaddr*)&from, &fl);
            if (n < 0) break;
            sendto(s, buf, (size_t)n, 0, (struct sockaddr*)&from, fl);
        }
        return 0;
    }
    if (argc < 5) { fprintf(stderr, "usage: %s server PORT | client HOST PORT MESSAGE\n", argv[0]); return 2; }
    struct hostent* he = gethostbyname(argv[2]);
    if (!he) { fprintf(stderr, "cannot resolve %s\n", argv[2]); return 1; }
    memcpy(&a.sin_addr, he->h_addr_list[0], 4);
    a.sin_port = htons((unsigned short)atoi(argv[3]));
    sendto(s, argv[4], strlen(argv[4]), 0, (struct sockaddr*)&a, sizeof a);
    char buf[1500];
    ssize_t n = mos_recvfrom_timeout(s, buf, sizeof buf - 1, 0, 2000);
    if (n < 0) { perror("no reply"); return 1; }
    buf[n] = 0;
    printf("udp echo reply: %s\n", buf);
    close(s);
    return 0;
}
