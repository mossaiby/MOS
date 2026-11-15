/* TCP client: connect, send a request, print the response.
 *   tcp_client HOST PORT [MESSAGE]   (default message: an HTTP/1.0 GET for "/") */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s HOST PORT [MESSAGE]\n", argv[0]); return 2; }
    struct hostent* he = gethostbyname(argv[1]);
    if (!he) { fprintf(stderr, "cannot resolve %s\n", argv[1]); return 1; }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)atoi(argv[2]));
    memcpy(&a.sin_addr, he->h_addr_list[0], 4);
    if (connect(s, (struct sockaddr*)&a, sizeof a) < 0) { perror("connect"); return 1; }
    char req[256];
    if (argc > 3) snprintf(req, sizeof req, "%s\n", argv[3]);
    else snprintf(req, sizeof req, "GET / HTTP/1.0\r\nHost: %s\r\n\r\n", argv[1]);
    send(s, req, strlen(req), 0);
    shutdown(s, SHUT_WR);
    char buf[1024];
    ssize_t n;
    long total = 0;
    while ((n = recv(s, buf, sizeof buf, 0)) > 0) {
        fwrite(buf, 1, (size_t)n, stdout);
        total += n;
    }
    printf("\n[tcp_client: received %ld bytes]\n", total);
    close(s);
    return 0;
}
