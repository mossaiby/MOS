/* Host-side unit tests for portable MOS components (formatter, MOSFS core).
 * Output: "HTEST <subsystem> <name> PASS|FAIL [details]" per test. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "mos_common.h"
#include "mosfs_core.h"

static int g_failed;
#define TEST(sub, name, cond)                                                       \
    do {                                                                            \
        int ok_ = (cond);                                                           \
        printf("HTEST %s %s %s\n", sub, name, ok_ ? "PASS" : "FAIL");               \
        if (!ok_) g_failed++;                                                       \
    } while (0)

/* ---- RAM block device */
static uint8_t* g_disk;
static uint32_t g_blocks;
static int ram_read(void* c, uint32_t b, void* buf) {
    (void)c;
    if (b >= g_blocks) return -MOS_EIO;
    memcpy(buf, g_disk + (size_t)b * MOSFS_BLOCK_SIZE, MOSFS_BLOCK_SIZE);
    return 0;
}
static int ram_write(void* c, uint32_t b, const void* buf) {
    (void)c;
    if (b >= g_blocks) return -MOS_EIO;
    memcpy(g_disk + (size_t)b * MOSFS_BLOCK_SIZE, buf, MOSFS_BLOCK_SIZE);
    return 0;
}
static uint64_t ram_now(void* c) { (void)c; return 1700000000; }
static mosfs_dev g_dev = {0, ram_read, ram_write, ram_now, malloc, free};

static void report(void* c, const char* m) { (void)c; printf("  fsck: %s\n", m); }

static int fmt(char* b, size_t n, const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    int r = mos_vsnprintf(b, n, f, ap);
    va_end(ap);
    return r;
}

static void test_format(void) {
    char b[128];
    fmt(b, sizeof b, "%d|%-3s|%05.1f|%x|%lld", -5, "a", 3.14159, 255u, -9000000000ll);
    TEST("common", "format_mixed", !strcmp(b, "-5|a  |003.1|ff|-9000000000"));
    TEST("common", "format_truncate", fmt(b, 3, "hello") == 5 && !strcmp(b, "he"));
}

static void test_mosfs(void) {
    g_blocks = 4096; /* 16 MiB */
    g_disk = calloc(g_blocks, MOSFS_BLOCK_SIZE);
    mosfs fs;
    TEST("mosfs", "format", mosfs_format(&g_dev, g_blocks, 0, "test") == 0);
    TEST("mosfs", "mount", mosfs_mount(&fs, &g_dev) == 0);
    uint32_t free0 = fs.sb.free_blocks;
    TEST("mosfs", "fresh_check", mosfs_check(&fs, report, 0) == 0);

    uint32_t d, f;
    TEST("mosfs", "mkdir", mosfs_create(&fs, "/bin", MOSFS_TYPE_DIR | 0755, &d) == 0);
    TEST("mosfs", "mkdir_exists", mosfs_create(&fs, "/bin", MOSFS_TYPE_DIR | 0755, &d) == -MOS_EEXIST);
    TEST("mosfs", "create_no_parent", mosfs_create(&fs, "/nope/x", MOSFS_TYPE_FILE | 0644, &f) == -MOS_ENOENT);
    TEST("mosfs", "create", mosfs_create(&fs, "/bin/hello", MOSFS_TYPE_FILE | 0644, &f) == 0);

    /* large file crossing direct, indirect and double-indirect ranges */
    size_t big = (12 + 1024 + 300) * (size_t)MOSFS_BLOCK_SIZE + 123;
    uint8_t* data = malloc(big);
    for (size_t i = 0; i < big; i++) data[i] = (uint8_t)(i * 7 + (i >> 12));
    TEST("mosfs", "write_large", mosfs_write(&fs, f, 0, data, big) == (int64_t)big);
    uint8_t* back = malloc(big);
    TEST("mosfs", "read_large", mosfs_read(&fs, f, 0, back, big) == (int64_t)big && !memcmp(data, back, big));
    TEST("mosfs", "read_offset", mosfs_read(&fs, f, 5000, back, 10) == 10 && !memcmp(back, data + 5000, 10));
    TEST("mosfs", "check_after_write", mosfs_check(&fs, report, 0) == 0);

    /* sparse write */
    uint32_t s;
    mosfs_create(&fs, "/sparse", MOSFS_TYPE_FILE | 0644, &s);
    TEST("mosfs", "sparse_write", mosfs_write(&fs, s, 10 * 1024 * 1024, "end", 3) == 3);
    uint8_t z[16];
    TEST("mosfs", "sparse_hole_zero", mosfs_read(&fs, s, 4096 * 3, z, 16) == 16 && z[0] == 0 && z[15] == 0);

    /* truncate */
    TEST("mosfs", "truncate", mosfs_truncate(&fs, f, 6000) == 0);
    mosfs_inode in;
    mosfs_read_inode(&fs, f, &in);
    TEST("mosfs", "truncate_size", in.size == 6000 && in.blocks == 2);
    TEST("mosfs", "check_after_truncate", mosfs_check(&fs, report, 0) == 0);

    /* many directory entries */
    int ok = 1;
    for (int i = 0; i < 200; i++) {
        char p[64];
        fmt(p, sizeof p, "/bin/file%03d", i);
        if (mosfs_create(&fs, p, MOSFS_TYPE_FILE | 0644, 0)) ok = 0;
    }
    uint32_t cookie = 0, count = 0;
    mosfs_dirent e;
    while (mosfs_readdir(&fs, d, &cookie, &e) == 1) count++;
    TEST("mosfs", "many_entries", ok && count == 201);

    /* rename / unlink / rmdir */
    uint32_t x;
    TEST("mosfs", "rename", mosfs_rename(&fs, "/bin/hello", "/hello2") == 0 && mosfs_lookup(&fs, "/hello2", &x) == 0 &&
                                x == f && mosfs_lookup(&fs, "/bin/hello", &x) == -MOS_ENOENT);
    TEST("mosfs", "rmdir_notempty", mosfs_rmdir(&fs, "/bin") == -MOS_ENOTEMPTY);
    TEST("mosfs", "rename_into_self", mosfs_rename(&fs, "/bin", "/bin/sub") == -MOS_EINVAL);
    for (int i = 0; i < 200; i++) {
        char p[64];
        fmt(p, sizeof p, "/bin/file%03d", i);
        mosfs_unlink(&fs, p);
    }
    TEST("mosfs", "rmdir", mosfs_rmdir(&fs, "/bin") == 0);
    TEST("mosfs", "unlink", mosfs_unlink(&fs, "/hello2") == 0 && mosfs_unlink(&fs, "/sparse") == 0);
    TEST("mosfs", "space_reclaimed", fs.sb.free_blocks == free0 - 0 + 0 || fs.sb.free_blocks >= free0 - 2);
    TEST("mosfs", "check_final", mosfs_check(&fs, report, 0) == 0);

    /* persistence: remount and verify */
    mosfs_create(&fs, "/persist", MOSFS_TYPE_FILE | 0644, &x);
    mosfs_write(&fs, x, 0, "MOS!", 4);
    mosfs_unmount(&fs);
    mosfs fs2;
    char buf[8] = {0};
    TEST("mosfs", "remount_persist", mosfs_mount(&fs2, &g_dev) == 0 && mosfs_lookup(&fs2, "/persist", &x) == 0 &&
                                         mosfs_read(&fs2, x, 0, buf, 8) == 4 && !strcmp(buf, "MOS!"));

    /* corruption is detected */
    mosfs_read_inode(&fs2, x, &in);
    in.blocks = 99;
    mosfs_write_inode(&fs2, x, &in);
    TEST("mosfs", "check_detects_corruption", mosfs_check(&fs2, 0, 0) > 0);
    free(data);
    free(back);
    free(g_disk);
}

int main(void) {
    test_format();
    test_mosfs();
    return g_failed ? 1 : 0;
}
