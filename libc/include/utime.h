#ifndef _UTIME_H
#define _UTIME_H
#include <sys/types.h>
struct utimbuf {
    time_t actime;
    time_t modtime;
};
/* MOS cannot set file times: fails with ENOSYS */
int utime(const char* path, const struct utimbuf* times);
#endif
