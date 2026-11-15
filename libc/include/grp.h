#ifndef _GRP_H
#define _GRP_H
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif
/* /etc/group: name:x:gid:member,member */
struct group {
    char* gr_name;
    char* gr_passwd;
    gid_t gr_gid;
    char** gr_mem;
};
struct group* getgrnam(const char* name);
struct group* getgrgid(gid_t gid);
/* Groups of `user`: `group` first, then every group listing the user. */
int getgrouplist(const char* user, gid_t group, gid_t* groups, int* ngroups);
int initgroups(const char* user, gid_t group); /* setgroups() with that list (root only) */
int setgroups(size_t n, const gid_t* list);
#ifdef __cplusplus
}
#endif
#endif
