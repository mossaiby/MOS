/* sysconf and getpagesize: in a file of their own so a program that defines getpagesize itself
 * (libiberty does) still links. */
#include <unistd.h>
#include <errno.h>
#include <mos/mos.h>

long sysconf(int name) {
    mos_sysinfo si;
    switch (name) {
    case _SC_ARG_MAX: return 131072;
    case _SC_CHILD_MAX: return 1024;
    case _SC_CLK_TCK: return 100;
    case _SC_OPEN_MAX: return 64;
    case _SC_PAGESIZE: return 4096;
    case _SC_NPROCESSORS_CONF: case _SC_NPROCESSORS_ONLN: case _SC_PHYS_PAGES: case _SC_AVPHYS_PAGES:
        if (mos_get_sysinfo(&si) < 0) return -1;
        if (name == _SC_PHYS_PAGES) return (long)(si.total_mem / 4096);
        if (name == _SC_AVPHYS_PAGES) return (long)(si.free_mem / 4096);
        return si.cpus ? (long)si.cpus : 1;
    }
    errno = EINVAL;
    return -1;
}
int getpagesize(void) { return 4096; }
