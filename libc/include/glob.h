#ifndef _GLOB_H
#define _GLOB_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    size_t gl_pathc; /* paths matched */
    char** gl_pathv; /* the paths, then a null pointer (after gl_offs null slots) */
    size_t gl_offs;  /* null slots reserved at the start of gl_pathv (GLOB_DOOFFS) */
} glob_t;
#define GLOB_ERR      0x01 /* stop at a directory that cannot be read */
#define GLOB_MARK     0x02 /* append / to directories */
#define GLOB_NOSORT   0x04 /* leave the paths in directory order */
#define GLOB_DOOFFS   0x08 /* reserve gl_offs null slots */
#define GLOB_NOCHECK  0x10 /* no match: return the pattern itself */
#define GLOB_APPEND   0x20 /* add to the paths of an earlier call */
#define GLOB_NOESCAPE 0x40 /* backslash is an ordinary character */
#define GLOB_NOSPACE  1
#define GLOB_ABORTED  2
#define GLOB_NOMATCH  3
int glob(const char* pattern, int flags, int (*errfunc)(const char* path, int err), glob_t* g);
void globfree(glob_t* g);
#ifdef __cplusplus
}
#endif
#endif
