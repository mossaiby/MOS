#ifndef _SYS_WAIT_H
#define _SYS_WAIT_H
#include <sys/types.h>
#include <mos/syscall.h>

#define WNOHANG MOS_WNOHANG
#define WUNTRACED 2   /* accepted; MOS has no stopped children */

#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WTERMSIG(s)    ((s) & 0x7f)
#define WIFEXITED(s)   (WTERMSIG(s) == 0)
#define WIFSIGNALED(s) (WTERMSIG(s) != 0 && WTERMSIG(s) != 0x7f)
#define WIFSTOPPED(s)  0
#define WIFCONTINUED(s) 0
#define WCOREDUMP(s)   0

#ifdef __cplusplus
extern "C" {
#endif
pid_t wait(int* status);
pid_t waitpid(pid_t pid, int* status, int flags);
#ifdef __cplusplus
}
#endif
#endif
