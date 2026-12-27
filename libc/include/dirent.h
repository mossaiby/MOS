#ifndef _DIRENT_H
#define _DIRENT_H
#include <mos/syscall.h>
#ifdef __cplusplus
extern "C" {
#endif
struct dirent {
    unsigned long d_ino;
    unsigned char d_type;
    char d_name[MOS_NAME_MAX + 1];
};
#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_BLK 6
#define DT_SOCK 12
#define DT_REG 8
#define DT_DIR 4
#define DT_CHR 2
#define DT_LNK 10
typedef struct DIR DIR;
DIR* opendir(const char* path);
struct dirent* readdir(DIR* d);
int closedir(DIR* d);
#ifdef __cplusplus
}
#endif
#endif
