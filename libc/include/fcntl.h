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
#define O_CLOEXEC MOS_O_CLOEXEC
#define F_DUPFD MOS_F_DUPFD
#define F_GETFD MOS_F_GETFD
#define F_SETFD MOS_F_SETFD
#define F_GETFL MOS_F_GETFL
#define F_SETFL MOS_F_SETFL
#define F_DUPFD_CLOEXEC MOS_F_DUPFD_CLOEXEC
#define FD_CLOEXEC MOS_FD_CLOEXEC
/* Record locks: advisory, owned by the process, dropped when it closes any descriptor of the
   file or exits; F_SETLKW fails with EDEADLK when waiting would deadlock. */
#define F_GETLK MOS_F_GETLK
#define F_SETLK MOS_F_SETLK
#define F_SETLKW MOS_F_SETLKW
#define F_RDLCK MOS_F_RDLCK
#define F_WRLCK MOS_F_WRLCK
#define F_UNLCK MOS_F_UNLCK
struct flock {
    short l_type;       /* F_RDLCK, F_WRLCK or F_UNLCK */
    short l_whence;     /* SEEK_SET, SEEK_CUR or SEEK_END */
    off_t l_start;
    off_t l_len;        /* 0: to the end of the file, however long */
    pid_t l_pid;        /* F_GETLK: the process holding a conflicting lock */
};
#ifdef __cplusplus
extern "C" {
#endif
int open(const char* path, int flags, ...);
int fcntl(int fd, int cmd, ...);
#ifdef __cplusplus
}
#endif
#endif
