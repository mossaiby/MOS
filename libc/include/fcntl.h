#ifndef _FCNTL_H
#define _FCNTL_H
#include <sys/types.h>
#include <mos/syscall.h>
#define O_RDONLY MOS_O_RDONLY
#define O_WRONLY MOS_O_WRONLY
#define O_RDWR MOS_O_RDWR
#define O_ACCMODE MOS_O_ACCMODE
#define O_CREAT MOS_O_CREAT
#define O_EXCL MOS_O_EXCL
#define O_TRUNC MOS_O_TRUNC
#define O_APPEND MOS_O_APPEND
#define O_NONBLOCK MOS_O_NONBLOCK
#define O_DIRECTORY MOS_O_DIRECTORY
#ifdef __cplusplus
extern "C" {
#endif
int open(const char* path, int flags, ...);
#ifdef __cplusplus
}
#endif
#endif
