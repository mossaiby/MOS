#ifndef _SYS_WAIT_H
#define _SYS_WAIT_H
#include <sys/types.h>
#include <mos/syscall.h>

#define WNOHANG MOS_WNOHANG
#define WUNTRACED MOS_WUNTRACED
#define WCONTINUED MOS_WCONTINUED

#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WTERMSIG(s)    ((s) & 0x7f)
#define WIFEXITED(s)   (WTERMSIG(s) == 0)
#define WSTOPSIG(s)    WEXITSTATUS(s)
#define WIFSIGNALED(s) (WTERMSIG(s) != 0 && WTERMSIG(s) != 0x7f)
#define WIFSTOPPED(s)  (((s) & 0xff) == 0x7f)
#define WIFCONTINUED(s) ((s) == MOS_WSTATUS_CONT)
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
