// File system integration tests (run on the real ATA disk + MOSFS root).
#include "core/ktest.h"
#include "fs/vfs.h"
#include "fs/file.h"
#include "mm/mm.h"
#include "mos_common.h"

KTEST("late", vfs_path_resolve) {
    char out[128];
    KEXPECT(fs::path_resolve("/home/user", "../x/./y//z/..", out, sizeof out) == 0 && !strcmp(out, "/home/x/y"));
    KEXPECT(fs::path_resolve("/", "..", out, sizeof out) == 0 && !strcmp(out, "/"));
    KEXPECT(fs::path_resolve("/a", "/b/c/", out, sizeof out) == 0 && !strcmp(out, "/b/c"));
    return true;
}

KTEST("late", vfs_file_rw) {
    mos_stat st;
    KEXPECT(fs::stat("/", &st) == 0 && st.type == MOS_FT_DIR);
    static char data[20000];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (char)('a' + i % 26);
    KEXPECT(fs::write_whole_file("/tmp/ktest.txt", data, sizeof data) == 0);
    KEXPECT(fs::stat("/tmp/ktest.txt", &st) == 0 && st.size == sizeof data && st.type == MOS_FT_FILE);
    uint8_t* back;
    size_t len;
    KEXPECT(fs::read_whole_file("/tmp/ktest.txt", &back, &len) == 0);
    KEXPECT(len == sizeof data && !memcmp(back, data, len));
    mm::kfree(back);
    // append + seek
    fs::File* f;
    KEXPECT(fs::open("/tmp/ktest.txt", MOS_O_WRONLY | MOS_O_APPEND, 0, &f) == 0);
    KEXPECT(f->ops->write(f, "END", 3) == 3);
    fs::file_unref(f);
    KEXPECT(fs::stat("/tmp/ktest.txt", &st) == 0 && st.size == sizeof data + 3);
    KEXPECT(fs::truncate("/tmp/ktest.txt", 10) == 0 && fs::stat("/tmp/ktest.txt", &st) == 0 && st.size == 10);
    KEXPECT(fs::unlink("/tmp/ktest.txt") == 0);
    KEXPECT(fs::stat("/tmp/ktest.txt", &st) == -MOS_ENOENT);
    return true;
}

KTEST("late", vfs_directories) {
    fs::rmdir("/tmp/kdir/sub");
    KEXPECT(fs::mkdir("/tmp/kdir", 0755) == 0);
    KEXPECT(fs::mkdir("/tmp/kdir", 0755) == -MOS_EEXIST);
    KEXPECT(fs::write_whole_file("/tmp/kdir/a", "1", 1) == 0);
    KEXPECT(fs::write_whole_file("/tmp/kdir/b", "22", 2) == 0);
    KEXPECT(fs::mkdir("/tmp/kdir/sub", 0755) == 0);
    fs::File* d;
    KEXPECT(fs::open("/tmp/kdir", MOS_O_RDONLY | MOS_O_DIRECTORY, 0, &d) == 0);
    mos_dirent ents[8];
    int n = d->ops->readdir(d, ents, 8);
    fs::file_unref(d);
    KEXPECT(n == 3);
    KEXPECT(fs::rename("/tmp/kdir/a", "/tmp/kdir/sub/a2") == 0);
    mos_stat st;
    KEXPECT(fs::stat("/tmp/kdir/sub/a2", &st) == 0 && st.size == 1);
    KEXPECT(fs::rmdir("/tmp/kdir") == -MOS_ENOTEMPTY);
    KEXPECT(fs::unlink("/tmp/kdir/sub/a2") == 0 && fs::rmdir("/tmp/kdir/sub") == 0);
    KEXPECT(fs::unlink("/tmp/kdir/b") == 0 && fs::rmdir("/tmp/kdir") == 0);
    KEXPECT(fs::open("/dev/null", MOS_O_RDWR, 0, &d) == 0);
    KEXPECT(d->ops->write(d, "x", 1) == 1);
    fs::file_unref(d);
    return true;
}

KTEST("late", vfs_pipe) {
    fs::File *r, *w;
    KEXPECT(fs::pipe_create(&r, &w) == 0);
    KEXPECT(w->ops->write(w, "hello", 5) == 5);
    char buf[8];
    KEXPECT(r->ops->read(r, buf, 8) == 5 && !memcmp(buf, "hello", 5));
    fs::file_unref(w);
    KEXPECT(r->ops->read(r, buf, 8) == 0); // EOF after writer closed
    fs::file_unref(r);
    return true;
}

// Disk persistence across reboots: the test runner boots twice and compares the counter.
KTEST("late", vfs_persistence_counter) {
    uint8_t* data;
    size_t len;
    int count = 0;
    if (fs::read_whole_file("/var/boot-count", &data, &len) == 0) {
        for (size_t i = 0; i < len && data[i] >= '0' && data[i] <= '9'; i++) count = count * 10 + (data[i] - '0');
        mm::kfree(data);
    }
    count++;
    char buf[16];
    int n = kern::ksnprintf(buf, sizeof buf, "%d", count);
    KEXPECT(fs::write_whole_file("/var/boot-count", buf, n) == 0);
    kern::kprintf("PERSIST-COUNT %d\n", count);
    return true;
}
