#ifndef _SYS_UTSNAME_H
#define _SYS_UTSNAME_H
#ifdef __cplusplus
extern "C" {
#endif
struct utsname {
    char sysname[65];
    char nodename[65];   /* "mos" (MOS has no host name of its own) */
    char release[65];
    char version[65];
    char machine[65];
};
int uname(struct utsname* u);
#ifdef __cplusplus
}
#endif
#endif
