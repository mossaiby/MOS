#include "fs/vfs.h"
#include "mos_common.h"

namespace fs {

int path_resolve(const char* cwd, const char* path, char* out, size_t n) {
    char buf[512];
    size_t len = 0;
    if (path[0] != '/') {
        len = strlcpy(buf, cwd && cwd[0] ? cwd : "/", sizeof buf);
        if (len >= sizeof buf - 1) return -MOS_ENAMETOOLONG;
        buf[len++] = '/';
    }
    size_t pl = strlen(path);
    if (len + pl >= sizeof buf) return -MOS_ENAMETOOLONG;
    memcpy(buf + len, path, pl + 1);
    // component walk
    size_t o = 0;
    out[o++] = '/';
    const char* s = buf;
    while (*s) {
        while (*s == '/') s++;
        if (!*s) break;
        const char* e = s;
        while (*e && *e != '/') e++;
        size_t cl = e - s;
        if (cl == 1 && s[0] == '.') {
        } else if (cl == 2 && s[0] == '.' && s[1] == '.') {
            if (o > 1) {
                o--;
                while (o > 1 && out[o - 1] != '/') o--;
                if (o > 1) o--;
            }
        } else {
            if (cl > MOS_NAME_MAX) return -MOS_ENAMETOOLONG;
            if (o > 1) out[o++] = '/';
            if (o + cl + 1 >= n) return -MOS_ENAMETOOLONG;
            memcpy(out + o, s, cl);
            o += cl;
        }
        s = e;
    }
    out[o] = 0;
    return 0;
}

// TEMPORARY (Phase 3): no file system mounted yet; replaced by MOSFS in Phase 4.
int read_whole_file(const char*, uint8_t**, size_t*) { return -MOS_ENOENT; }

} // namespace fs
