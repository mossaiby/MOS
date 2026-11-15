/* Process creation: spawn a child with a pipe as its stdout, read its output, wait. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <mos/mos.h>

int main(void) {
    int fds[2];
    if (pipe(fds)) { perror("pipe"); return 1; }
    char* argv[] = {"echo", "message", "from", "child", 0};
    int stdio_fds[3] = {0, fds[1], 2};
    pid_t pid = mos_spawn("/bin/echo", argv, 0, stdio_fds, 0);
    close(fds[1]);
    if (pid < 0) { perror("spawn"); return 1; }
    char buf[256];
    ssize_t n, total = 0;
    while ((n = read(fds[0], buf + total, sizeof buf - 1 - total)) > 0) total += n;
    buf[total] = 0;
    int status;
    waitpid(pid, &status, 0);
    printf("child %d exited with %d, said: %s", pid, WEXITSTATUS(status), buf);
    return 0;
}
