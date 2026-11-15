#ifndef _SHADOW_H
#define _SHADOW_H
#ifdef __cplusplus
extern "C" {
#endif
/* /etc/shadow (mode 0600, root only): name:hash: */
struct spwd {
    char* sp_namp;
    char* sp_pwdp;
};
struct spwd* getspnam(const char* name);
#ifdef __cplusplus
}
#endif
#endif
