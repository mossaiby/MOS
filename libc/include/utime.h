#ifndef _UTIME_H
#define _UTIME_H
#include <sys/types.h>
struct utimbuf {
    time_t actime;
    time_t modtime;
};
#ifdef __cplusplus
extern "C" {
#endif
/* times null: both now (needs write permission); otherwise the owner only. Whole seconds. */
int utime(const char* path, const struct utimbuf* times);
#ifdef __cplusplus
}
#endif
#endif
