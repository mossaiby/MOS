#ifndef _SYS_RANDOM_H
#define _SYS_RANDOM_H
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Kernel random bytes (RDRAND when available). flags are ignored. */
ssize_t getrandom(void* buf, size_t len, unsigned flags);
#ifdef __cplusplus
}
#endif
#endif
