#ifndef _SYS_PTRACE_H
#define _SYS_PTRACE_H
/* Process tracing for debuggers (see ptrace(3)). */
#include <sys/types.h>
#include <mos/syscall.h>

#define PTRACE_TRACEME    MOS_PTRACE_TRACEME
#define PTRACE_PEEKTEXT   MOS_PTRACE_PEEKDATA
#define PTRACE_PEEKDATA   MOS_PTRACE_PEEKDATA
#define PTRACE_POKETEXT   MOS_PTRACE_POKEDATA
#define PTRACE_POKEDATA   MOS_PTRACE_POKEDATA
#define PTRACE_CONT       MOS_PTRACE_CONT
#define PTRACE_KILL       MOS_PTRACE_KILL
#define PTRACE_SINGLESTEP MOS_PTRACE_SINGLESTEP
#define PTRACE_GETREGS    MOS_PTRACE_GETREGS
#define PTRACE_SETREGS    MOS_PTRACE_SETREGS
#define PTRACE_ATTACH     MOS_PTRACE_ATTACH
#define PTRACE_DETACH     MOS_PTRACE_DETACH
#define PTRACE_GETSIGINFO MOS_PTRACE_GETSIGINFO
#define PTRACE_SETWATCH   MOS_PTRACE_SETWATCH /* MOS: addr slot, data const mos_watch* */

/* The registers of PTRACE_GETREGS / PTRACE_SETREGS (mos_regs in <mos/syscall.h>). */
typedef mos_regs ptrace_regs_t;

#ifdef __cplusplus
extern "C" {
#endif
/* PTRACE_PEEKDATA returns the word read (check errno, which is 0 on success, to tell -1
 * apart from an error); the other requests return 0, or -1 with errno set. */
long ptrace(int request, pid_t pid, void* addr, void* data);
#ifdef __cplusplus
}
#endif
#endif
