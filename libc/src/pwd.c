/* User and group database: /etc/passwd, /etc/group, /etc/shadow; credential calls. */
#include <pwd.h>
#include <grp.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <mos/usys.h>
#include <mos/syscall.h>
#include "libc_internal.h"

#define R(x) __mos_ret(x)

/* ---- credentials */
static mos_cred cred(void) {
    mos_cred c;
    mos_syscall1(SYS_GETCRED, &c);
    return c;
}
uid_t getuid(void) { return cred().uid; }
uid_t geteuid(void) { return cred().euid; }
gid_t getgid(void) { return cred().gid; }
gid_t getegid(void) { return cred().egid; }
int setuid(uid_t uid) { return (int)R(mos_syscall1(SYS_SETUID, uid)); }
int setgid(gid_t gid) { return (int)R(mos_syscall1(SYS_SETGID, gid)); }
int setgroups(size_t n, const gid_t* list) { return (int)R(mos_syscall2(SYS_SETGROUPS, n, list)); }
int getgroups(int size, gid_t* list) {
    mos_cred c = cred();
    if (size == 0) return (int)c.ngroups;
    if ((uint32_t)size < c.ngroups) { errno = EINVAL; return -1; }
    for (uint32_t i = 0; i < c.ngroups; i++) list[i] = c.groups[i];
    return (int)c.ngroups;
}
int chmod(const char* path, mode_t mode) { return (int)R(mos_syscall2(SYS_CHMOD, path, mode)); }
int chown(const char* path, uid_t uid, gid_t gid) { return (int)R(mos_syscall3(SYS_CHOWN, path, uid, gid)); }
mode_t umask(mode_t mask) { return (mode_t)mos_syscall1(SYS_UMASK, mask); }
int access(const char* path, int mode) { return (int)R(mos_syscall2(SYS_ACCESS, path, mode)); }

/* ---- line-oriented databases */
#define LINE 512

static int split(char* line, char** f, int max) {
    int n = 0;
    char* p = line;
    while (n < max) {
        f[n++] = p;
        char* c = strchr(p, ':');
        if (!c) break;
        *c = 0;
        p = c + 1;
    }
    char* nl = strchr(f[n - 1], '\n');
    if (nl) *nl = 0;
    return n;
}

static struct passwd g_pw;
static char g_pwline[LINE];
static FILE* g_pwf;

void setpwent(void) {
    if (g_pwf) rewind(g_pwf);
}
void endpwent(void) {
    if (g_pwf) fclose(g_pwf);
    g_pwf = 0;
}

struct passwd* getpwent(void) {
    if (!g_pwf) g_pwf = fopen("/etc/passwd", "r");
    if (!g_pwf) return 0;
    while (fgets(g_pwline, sizeof g_pwline, g_pwf)) {
        if (g_pwline[0] == '#' || g_pwline[0] == '\n') continue;
        char* f[7];
        if (split(g_pwline, f, 7) < 7) continue;
        g_pw.pw_name = f[0];
        g_pw.pw_passwd = f[1];
        g_pw.pw_uid = (uid_t)strtoul(f[2], 0, 10);
        g_pw.pw_gid = (gid_t)strtoul(f[3], 0, 10);
        g_pw.pw_gecos = f[4];
        g_pw.pw_dir = f[5];
        g_pw.pw_shell = f[6];
        return &g_pw;
    }
    return 0;
}

static struct passwd* pw_find(const char* name, uid_t uid, int by_name) {
    endpwent();
    struct passwd* p;
    while ((p = getpwent()))
        if (by_name ? !strcmp(p->pw_name, name) : p->pw_uid == uid) break;
    endpwent();
    return p;
}
struct passwd* getpwnam(const char* name) { return pw_find(name, 0, 1); }
struct passwd* getpwuid(uid_t uid) { return pw_find(0, uid, 0); }

static struct group g_gr;
static char g_grline[LINE];
static char* g_members[32];

static struct group* gr_scan(FILE* f) {
    while (fgets(g_grline, sizeof g_grline, f)) {
        if (g_grline[0] == '#' || g_grline[0] == '\n') continue;
        char* fld[4];
        if (split(g_grline, fld, 4) < 3) continue;
        g_gr.gr_name = fld[0];
        g_gr.gr_passwd = fld[1];
        g_gr.gr_gid = (gid_t)strtoul(fld[2], 0, 10);
        int n = 0;
        char* m = fld[3];
        while (m && *m && n < 31) {
            g_members[n++] = m;
            char* c = strchr(m, ',');
            if (!c) break;
            *c = 0;
            m = c + 1;
        }
        g_members[n] = 0;
        g_gr.gr_mem = g_members;
        return &g_gr;
    }
    return 0;
}

static struct group* gr_find(const char* name, gid_t gid, int by_name) {
    FILE* f = fopen("/etc/group", "r");
    if (!f) return 0;
    struct group* g;
    while ((g = gr_scan(f)))
        if (by_name ? !strcmp(g->gr_name, name) : g->gr_gid == gid) break;
    fclose(f);
    return g;
}
struct group* getgrnam(const char* name) { return gr_find(name, 0, 1); }
struct group* getgrgid(gid_t gid) { return gr_find(0, gid, 0); }

int getgrouplist(const char* user, gid_t group, gid_t* groups, int* ngroups) {
    int n = 0, max = *ngroups;
    if (n < max) groups[n] = group;
    n++;
    FILE* f = fopen("/etc/group", "r");
    if (f) {
        struct group* g;
        while ((g = gr_scan(f))) {
            if (g->gr_gid == group) continue;
            for (char** m = g->gr_mem; *m; m++) {
                if (strcmp(*m, user)) continue;
                if (n < max) groups[n] = g->gr_gid;
                n++;
                break;
            }
        }
        fclose(f);
    }
    *ngroups = n;
    return n <= max ? n : -1;
}

int initgroups(const char* user, gid_t group) {
    gid_t list[MOS_NGROUPS];
    int n = MOS_NGROUPS;
    if (getgrouplist(user, group, list, &n) < 0) n = MOS_NGROUPS;
    return setgroups((size_t)n, list);
}

static struct spwd g_sp;
static char g_spline[LINE];

struct spwd* getspnam(const char* name) {
    FILE* f = fopen("/etc/shadow", "r");
    if (!f) return 0;
    struct spwd* r = 0;
    while (fgets(g_spline, sizeof g_spline, f)) {
        char* fld[3];
        if (split(g_spline, fld, 3) < 2 || strcmp(fld[0], name)) continue;
        g_sp.sp_namp = fld[0];
        g_sp.sp_pwdp = fld[1];
        r = &g_sp;
        break;
    }
    fclose(f);
    return r;
}
