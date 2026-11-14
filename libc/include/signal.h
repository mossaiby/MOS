#ifndef _SIGNAL_H
#define _SIGNAL_H
/* MOS has no POSIX signal delivery yet: kill() terminates the target process. */
#include <sys/types.h>
#define SIGINT 2
#define SIGKILL 9
#define SIGTERM 15
#ifdef __cplusplus
extern "C" {
#endif
int kill(pid_t pid, int sig);
#ifdef __cplusplus
}
#endif
#endif
