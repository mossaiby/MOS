// /dev: console, null, zero, dsp (USB audio output: 48 kHz 16-bit stereo PCM, write only).
#include "fs/vfs.h"
#include "fs/file.h"
#include "drivers/console.h"
#include "drivers/usb.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace fs {

static int64_t null_read(File*, void*, size_t) { return 0; }
static int64_t null_write(File*, const void*, size_t n) { return (int64_t)n; }
static int64_t zero_read(File*, void* b, size_t n) {
    memset(b, 0, n);
    return (int64_t)n;
}
static int dev_stat(File*, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_DEV;
    st->mode = 0666;
    return 0;
}
static const FileOps g_null = {null_read, null_write, nullptr, nullptr, dev_stat, nullptr, nullptr, nullptr};
static const FileOps g_zero = {zero_read, null_write, nullptr, nullptr, dev_stat, nullptr, nullptr, nullptr};

static int64_t dsp_write(File*, const void* b, size_t n) { return usb::audio_write(b, n & ~(size_t)3); }
static int dsp_fsync(File*, bool) {
    usb::audio_drain();
    return 0;
}
static void dsp_close(File*) { usb::audio_close(); }
static const FileOps g_dsp = {nullptr, dsp_write, nullptr, nullptr, dev_stat, nullptr, dsp_close, nullptr, dsp_fsync,
                              nullptr};

static const char* const k_names[] = {"console", "null", "zero", "dsp"};
static constexpr int N = 4;

static int dir_readdir(File* f, mos_dirent* out, int max) {
    int n = 0;
    while (n < max && f->offset < (uint64_t)N) {
        out[n].inode = (uint32_t)f->offset + 1;
        out[n].type = MOS_FT_DEV;
        strlcpy(out[n].name, k_names[f->offset], sizeof out[n].name);
        f->offset++;
        n++;
    }
    return n;
}
static int dir_stat(File*, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_DIR;
    st->mode = 0755;
    return 0;
}
static const FileOps g_dir = {nullptr, nullptr, nullptr, dir_readdir, dir_stat, nullptr, nullptr, nullptr};

static int find(const char* rel) {
    for (int i = 0; i < N; i++)
        if (!strcmp(rel + 1, k_names[i])) return i;
    return -1;
}

static int d_open(Mount*, const char* rel, uint32_t flags, uint32_t, File** out) {
    if (!strcmp(rel, "/")) {
        *out = file_new(&g_dir, nullptr, flags, MOS_FT_DIR);
        return *out ? 0 : -MOS_ENOMEM;
    }
    switch (find(rel)) {
    case 0: *out = dev::console::open(); (*out)->flags = flags; break;
    case 1: *out = file_new(&g_null, nullptr, flags, MOS_FT_DEV); break;
    case 2: *out = file_new(&g_zero, nullptr, flags, MOS_FT_DEV); break;
    case 3: {
        int r = usb::audio_open();
        if (r < 0) return r;
        if (!(*out = file_new(&g_dsp, nullptr, flags, MOS_FT_DEV))) usb::audio_close();
        break;
    }
    default: return -MOS_ENOENT;
    }
    return *out ? 0 : -MOS_ENOMEM;
}

static int d_stat(Mount*, const char* rel, mos_stat* st) {
    if (!strcmp(rel, "/")) return dir_stat(nullptr, st);
    if (find(rel) < 0) return -MOS_ENOENT;
    return dev_stat(nullptr, st);
}

static const FsOps g_devfs = {d_open, d_stat, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                               nullptr, nullptr, nullptr}; // devices are open to every user

void devfs_init() { mount("/dev", &g_devfs, nullptr, "devfs"); }

} // namespace fs
