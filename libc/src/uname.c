/* uname over mos_uname. */
#include <sys/utsname.h>
#include <string.h>
#include <mos/mos.h>

static void copy(char* to, const char* from, size_t n) {
    size_t i = 0;
    for (; i < n && from[i] && i < 64; i++) to[i] = from[i];
    to[i] = 0;
}

int uname(struct utsname* u) {
    mos_utsname m;
    if (mos_uname(&m) < 0) return -1;
    memset(u, 0, sizeof *u);
    copy(u->sysname, m.sysname, sizeof m.sysname);
    strcpy(u->nodename, "mos");
    copy(u->release, m.release, sizeof m.release);
    copy(u->version, m.version, sizeof m.version);
    copy(u->machine, m.machine, sizeof m.machine);
    return 0;
}
