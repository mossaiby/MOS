/* Host-side unit tests for portable MOS components (formatter, MOSFS core).
 * Output: "HTEST <subsystem> <name> PASS|FAIL [details]" per test. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "mos_common.h"
#include "mosfs_core.h"
#include <mos/mosgui.h>
#include "../../libc/include/mos/crypt.h"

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
static mosfs_dev g_dev = {0, ram_read, ram_write, ram_now, malloc, free, 0, 0, 0};

static uint32_t g_open_ino; /* the inode the fake in_use hook reports as open */
static int fake_in_use(void* c, uint32_t ino) { (void)c; return ino == g_open_ino; }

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
    /* rename over an existing file replaces it in place and frees the old one */
    uint32_t r1, r2;
    mosfs_create(&fs, "/ra", MOSFS_TYPE_FILE | 0644, &r1);
    mosfs_create(&fs, "/rb", MOSFS_TYPE_FILE | 0644, &r2);
    mosfs_write(&fs, r1, 0, "AAAA", 4);
    mosfs_write(&fs, r2, 0, "BBBB", 4);
    mosfs_read_inode(&fs, r2, &in);
    TEST("mosfs", "rename_replace", mosfs_rename(&fs, "/ra", "/rb") == 0 && mosfs_lookup(&fs, "/rb", &x) == 0 &&
                                        x == r1 && mosfs_lookup(&fs, "/ra", &x) == -MOS_ENOENT);
    mosfs_read_inode(&fs, r2, &in);
    TEST("mosfs", "rename_replace_frees", in.mode == 0 && mosfs_check(&fs, report, 0) == 0);

    /* an open file keeps its data after unlink, until released */
    fs.dev.in_use = fake_in_use;
    g_open_ino = r1;
    uint32_t before = fs.sb.free_blocks;
    TEST("mosfs", "unlink_open", mosfs_unlink(&fs, "/rb") == 0 && mosfs_lookup(&fs, "/rb", &x) == -MOS_ENOENT);
    char ob[4];
    mosfs_read_inode(&fs, r1, &in);
    TEST("mosfs", "orphan_kept", in.mode != 0 && in.links == 0 && mosfs_read(&fs, r1, 0, ob, 4) == 4 &&
                                     !memcmp(ob, "AAAA", 4) && fs.sb.free_blocks == before);
    uint32_t r3;
    mosfs_create(&fs, "/rc", MOSFS_TYPE_FILE | 0644, &r3);
    TEST("mosfs", "orphan_not_reused", r3 != r1);
    mosfs_unlink(&fs, "/rc");
    fs.dev.in_use = 0;
    TEST("mosfs", "orphan_release", mosfs_release(&fs, r1) == 0 && (mosfs_read_inode(&fs, r1, &in), in.mode == 0) &&
                                        fs.sb.free_blocks == before + 1);
    TEST("mosfs", "release_linked_noop", mosfs_release(&fs, f) == 0 && mosfs_lookup(&fs, "/hello2", &x) == 0);
    TEST("mosfs", "check_after_orphan", mosfs_check(&fs, report, 0) == 0);

    /* offsets past the largest file are refused, not wrapped to block 0 */
    TEST("mosfs", "write_past_max", mosfs_write(&fs, f, (uint64_t)1 << 50, "x", 1) == -MOS_EFBIG);
    TEST("mosfs", "truncate_past_max", mosfs_truncate(&fs, f, (uint64_t)1 << 50) == -MOS_EFBIG);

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

    /* access control lists: one block per inode, counted, checked and freed with the inode */
    {
        uint32_t a, fb = fs.sb.free_blocks;
        mosfs_create(&fs, "/acl", MOSFS_TYPE_FILE | 0600, &a);
        mosfs_write(&fs, a, 0, "secret", 6);
        mosfs_acl_entry e[2] = {{MOS_ACL_GROUP_OBJ, 0, 0}, {MOS_ACL_USER, 4, 1000}}, got[MOSFS_ACL_MAX];
        TEST("mosfs", "acl_write", mosfs_acl_write(&fs, a, 0640, e, 2) == 0 && mosfs_read_inode(&fs, a, &in) == 0 &&
                                       in.acl != 0 && in.blocks == 2 && (in.mode & 0777) == 0640);
        TEST("mosfs", "acl_read", mosfs_acl_read(&fs, &in, got, MOSFS_ACL_MAX) == 2 && got[1].tag == MOS_ACL_USER &&
                                      got[1].perm == 4 && got[1].id == 1000);
        TEST("mosfs", "acl_read_range", mosfs_acl_read(&fs, &in, got, 1) == -MOS_ERANGE);
        TEST("mosfs", "acl_check", mosfs_check(&fs, report, 0) == 0);
        TEST("mosfs", "acl_truncate_keeps", mosfs_truncate(&fs, a, 0) == 0 && mosfs_read_inode(&fs, a, &in) == 0 &&
                                                in.acl != 0 && in.blocks == 1 && mosfs_check(&fs, report, 0) == 0);
        TEST("mosfs", "acl_remove", mosfs_acl_write(&fs, a, 0600, 0, 0) == 0 && mosfs_read_inode(&fs, a, &in) == 0 &&
                                        in.acl == 0 && in.blocks == 0 && mosfs_check(&fs, report, 0) == 0);
        mosfs_acl_write(&fs, a, 0640, e, 2);
        TEST("mosfs", "acl_freed_on_unlink", mosfs_unlink(&fs, "/acl") == 0 && fs.sb.free_blocks == fb &&
                                                 mosfs_check(&fs, report, 0) == 0);
    }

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

/* ---- crash consistency
 * A workload runs against a device that loses power after `budget` physical writes
 * (later writes are dropped). The surviving image is mounted (journal replay) and must
 * pass mosfs_check; every file must be empty or hold exactly its own pattern (file data
 * is ordered before the metadata that exposes it, freed blocks are not reused early).
 * Two device models: write-through, and a write-back cache that writes dirty blocks in
 * dirty order (data keeps its first dirty position) when synced, like the kernel cache. */
static uint32_t c_blocks;
static uint8_t* c_disk;        /* durable */
static uint8_t* c_cache;       /* newest contents (write-back model) */
static uint64_t* c_stamp;
static uint8_t* c_dirty;
static uint64_t c_clock;
static long c_budget, c_writes;
static int c_writeback;

static void c_phys(uint32_t b, const void* buf) {
    c_writes++;
    if (c_budget >= 0 && c_writes > c_budget) return; /* power is gone */
    memcpy(c_disk + (size_t)b * MOSFS_BLOCK_SIZE, buf, MOSFS_BLOCK_SIZE);
}
static int c_read(void* c, uint32_t b, void* buf) {
    (void)c;
    if (b >= c_blocks) return -MOS_EIO;
    memcpy(buf, (c_writeback ? c_cache : c_disk) + (size_t)b * MOSFS_BLOCK_SIZE, MOSFS_BLOCK_SIZE);
    return 0;
}
static int c_write_common(uint32_t b, const void* buf, int data) {
    if (b >= c_blocks) return -MOS_EIO;
    if (!c_writeback) { c_phys(b, buf); return 0; }
    memcpy(c_cache + (size_t)b * MOSFS_BLOCK_SIZE, buf, MOSFS_BLOCK_SIZE);
    if (!(data && c_dirty[b])) c_stamp[b] = ++c_clock;
    c_dirty[b] = 1;
    return 0;
}
static int c_write(void* c, uint32_t b, const void* buf) { (void)c; return c_write_common(b, buf, 0); }
static int c_write_data(void* c, uint32_t b, const void* buf) { (void)c; return c_write_common(b, buf, 1); }
static int c_sync(void* c) {
    (void)c;
    for (;;) { /* write the oldest dirty block until none is left */
        uint32_t best = 0;
        uint64_t bs = 0;
        for (uint32_t b = 0; b < c_blocks; b++)
            if (c_dirty[b] && (!bs || c_stamp[b] < bs)) { bs = c_stamp[b]; best = b; }
        if (!bs) return 0;
        c_phys(best, c_cache + (size_t)best * MOSFS_BLOCK_SIZE);
        c_dirty[best] = 0;
    }
}
static mosfs_dev c_dev_wt = {0, c_read, c_write, ram_now, malloc, free, 0, 0, 0};
static mosfs_dev c_dev_wb = {0, c_read, c_write, ram_now, malloc, free, c_write_data, c_sync, 0};
static int r_read(void* c, uint32_t b, void* buf) {
    (void)c;
    memcpy(buf, c_disk + (size_t)b * MOSFS_BLOCK_SIZE, MOSFS_BLOCK_SIZE);
    return 0;
}
static int r_write(void* c, uint32_t b, const void* buf) {
    (void)c;
    memcpy(c_disk + (size_t)b * MOSFS_BLOCK_SIZE, buf, MOSFS_BLOCK_SIZE);
    return 0;
}
static mosfs_dev r_dev = {0, r_read, r_write, ram_now, malloc, free, 0, 0, 0};

static uint8_t pat(int file, size_t i) { return (uint8_t)(file * 37 + i * 11 + (i >> 12)); }
static size_t pat_len(int file) { return 3000 + (size_t)file * 2711; }

static void workload(mosfs* fs) {
    static uint8_t buf[40000];
    char p[32], q[32];
    for (int i = 0; i < 12; i++) {
        uint32_t ino;
        fmt(p, sizeof p, "/f%d", i);
        if (mosfs_create(fs, p, MOSFS_TYPE_FILE | 0644, &ino) == 0) {
            for (size_t k = 0; k < pat_len(i); k++) buf[k] = pat(i, k);
            mosfs_write(fs, ino, 0, buf, pat_len(i));
        }
        if (i % 3 == 2) {
            fmt(p, sizeof p, "/f%d", i - 1);
            fmt(q, sizeof q, "/d%d", i % 2);
            mosfs_create(fs, q, MOSFS_TYPE_DIR | 0755, 0);
            fmt(q, sizeof q, "/d%d/f%d", i % 2, i - 1);
            mosfs_rename(fs, p, q);
        }
        if (i >= 2 && i % 2 == 0) { /* free blocks that later files may reuse */
            fmt(p, sizeof p, "/f%d", i - 2);
            mosfs_unlink(fs, p);
        }
        if (i % 4 == 3 && c_writeback) c_sync(0); /* the periodic flusher */
    }
}

static int verify_file(mosfs* fs, const char* path, int file) {
    uint32_t ino;
    if (mosfs_lookup(fs, path, &ino)) return 1; /* absent is fine */
    mosfs_inode in;
    if (mosfs_read_inode(fs, ino, &in)) return 0;
    if (in.size == 0) return 1;
    if (in.size != pat_len(file)) return 0;
    static uint8_t buf[40000];
    if (mosfs_read(fs, ino, 0, buf, in.size) != (int64_t)in.size) return 0;
    for (size_t k = 0; k < in.size; k++)
        if (buf[k] != pat(file, k)) return 0;
    return 1;
}

static int recover_and_verify(long budget, int* problems) {
    mosfs fs;
    int r = mosfs_mount(&fs, &r_dev);
    if (r) return 0;
    *problems = mosfs_check(&fs, 0, 0);
    int ok = *problems == 0;
    char p[32];
    for (int i = 0; i < 12 && ok; i++) {
        fmt(p, sizeof p, "/f%d", i);
        ok = verify_file(&fs, p, i);
        for (int d = 0; d < 2 && ok; d++) {
            fmt(p, sizeof p, "/d%d/f%d", d, i);
            ok = verify_file(&fs, p, i);
        }
    }
    if (!ok) printf("  crash after %ld writes: %d fsck problem(s) or bad file contents\n", budget, *problems);
    mosfs_unmount(&fs);
    return ok;
}

static void test_crash(int writeback) {
    c_blocks = 1024; /* 4 MiB, 64-block journal */
    c_disk = calloc(c_blocks, MOSFS_BLOCK_SIZE);
    c_cache = calloc(c_blocks, MOSFS_BLOCK_SIZE);
    c_stamp = calloc(c_blocks, sizeof(uint64_t));
    c_dirty = calloc(c_blocks, 1);
    uint8_t* fresh = malloc((size_t)c_blocks * MOSFS_BLOCK_SIZE);
    mosfs_format(&r_dev, c_blocks, 0, "crash");
    memcpy(fresh, c_disk, (size_t)c_blocks * MOSFS_BLOCK_SIZE);
    const mosfs_dev* dev = writeback ? &c_dev_wb : &c_dev_wt;
    c_writeback = writeback;
    /* reference run: count physical writes */
    mosfs fs;
    c_budget = -1;
    c_writes = 0;
    memcpy(c_cache, fresh, (size_t)c_blocks * MOSFS_BLOCK_SIZE);
    memset(c_dirty, 0, c_blocks);
    int ok = mosfs_mount(&fs, dev) == 0;
    long base = c_writes;
    workload(&fs);
    ok = ok && mosfs_unmount(&fs) == 0;
    long total = c_writes - base;
    int problems = 0;
    ok = ok && recover_and_verify(-1, &problems);
    TEST("mosfs", writeback ? "journal_writeback_reference" : "journal_reference", ok);
    printf("  workload: %ld physical writes (%s)\n", total, writeback ? "write-back" : "write-through");
    /* crash after every possible number of writes */
    long failures = 0, runs = 0, replays = 0;
    for (long k = 0; k <= total; k++) {
        memcpy(c_disk, fresh, (size_t)c_blocks * MOSFS_BLOCK_SIZE);
        memcpy(c_cache, fresh, (size_t)c_blocks * MOSFS_BLOCK_SIZE);
        memset(c_dirty, 0, c_blocks);
        c_writes = 0;
        c_budget = -1;
        if (mosfs_mount(&fs, dev)) { failures++; continue; }
        c_budget = c_writes + k; /* the power fails after k more writes */
        workload(&fs);
        mosfs_unmount(&fs); /* writes after the budget are lost */
        runs++;
        mosfs probe;
        if (mosfs_mount(&probe, &r_dev) == 0) {
            replays += probe.replayed ? 1 : 0;
            mosfs_unmount(&probe);
        }
        /* mount again (the probe already replayed): recovery must be idempotent */
        if (!recover_and_verify(k, &problems)) failures++;
    }
    printf("  %ld crash points, %ld with journal replay, %ld failed\n", runs, replays, failures);
    TEST("mosfs", writeback ? "journal_crash_writeback" : "journal_crash_writethrough", failures == 0 && runs > 50);
    free(fresh);
    free(c_disk);
    free(c_cache);
    free(c_stamp);
    free(c_dirty);
}

static void test_journal_basics(void) {
    g_blocks = 4096;
    g_disk = calloc(g_blocks, MOSFS_BLOCK_SIZE);
    mosfs fs;
    TEST("mosfs", "journal_format", mosfs_format(&g_dev, g_blocks, 0, "j") == 0 && mosfs_mount(&fs, &g_dev) == 0 &&
                                        fs.journal && fs.sb.journal_blocks == 64);
    /* many small transactions wrap the log (checkpoints) */
    uint32_t ino;
    mosfs_create(&fs, "/log", MOSFS_TYPE_FILE | 0644, &ino);
    int ok = 1;
    for (int i = 0; i < 500 && ok; i++) ok = mosfs_write(&fs, ino, (uint64_t)i * 100, "0123456789", 10) == 10;
    TEST("mosfs", "journal_wraps", ok && fs.checkpoints > 3 && mosfs_check(&fs, report, 0) == 0);
    /* a large write (many data blocks, indirect tables) stays consistent */
    static uint8_t big[8 << 20];
    memset(big, 0x5A, sizeof big);
    uint32_t b;
    mosfs_create(&fs, "/big", MOSFS_TYPE_FILE | 0644, &b);
    TEST("mosfs", "journal_large_write", mosfs_write(&fs, b, 0, big, sizeof big) == (int64_t)sizeof big &&
                                             mosfs_check(&fs, report, 0) == 0);
    /* replay: a committed transaction whose home writes never reached the disk */
    size_t bytes = (size_t)g_blocks * MOSFS_BLOCK_SIZE;
    mosfs_sync(&fs, 0);
    uint8_t* before = malloc(bytes);
    memcpy(before, g_disk, bytes);
    mosfs_create(&fs, "/after", MOSFS_TYPE_FILE | 0644, &ino);
    uint32_t js = fs.sb.journal_start, je = js + fs.sb.journal_blocks;
    for (uint32_t blk = 0; blk < g_blocks; blk++) /* keep only the journal region of the new state */
        if (blk < js || blk >= je) memcpy(g_disk + (size_t)blk * MOSFS_BLOCK_SIZE, before + (size_t)blk * MOSFS_BLOCK_SIZE,
                                          MOSFS_BLOCK_SIZE);
    free(before);
    mosfs fs3;
    int lost = mosfs_mount(&fs3, &g_dev) == 0 ? mosfs_lookup(&fs3, "/after", &ino) : -1;
    TEST("mosfs", "journal_replay_restores_commit", lost == 0 && fs3.replayed >= 1 && mosfs_check(&fs3, report, 0) == 0);
    mosfs_unmount(&fs3);
    /* volumes without a journal still work */
    TEST("mosfs", "no_journal_volume", mosfs_format_ex(&g_dev, g_blocks, 0, "nj", -1) == 0 &&
                                           mosfs_mount(&fs, &g_dev) == 0 && !fs.journal &&
                                           mosfs_create(&fs, "/x", MOSFS_TYPE_FILE | 0644, &ino) == 0 &&
                                           mosfs_check(&fs, report, 0) == 0);
    mosfs_unmount(&fs);
    free(g_disk);
}

/* ---- TrueType rasteriser (libgui/ttf.c) */
/* ttf.c falls back to the bitmap font when no TrueType font is given; not used here. */
int mgui_text(mgui_canvas* c, int x, int y, const char* s, uint32_t color) {
    (void)c; (void)x; (void)y; (void)color;
    return (int)strlen(s) * 8;
}

static uint32_t g_img[128 * 96];

static mgui_canvas blank(void) {
    for (int i = 0; i < 128 * 96; i++) g_img[i] = 0xFFFFFF;
    mgui_canvas c = {g_img, 128, 96, 128, 0, 0, 128, 96};
    return c;
}

static int dark(int x, int y) { return (g_img[y * 128 + x] & 0xFF) < 128; }

static int runs(int y) { /* dark runs along a row */
    int n = 0;
    for (int x = 0; x < 128; x++) if (dark(x, y) && (x == 0 || !dark(x - 1, y))) n++;
    return n;
}

static int dark_rows_above(int y_limit) {
    int n = 0;
    for (int y = 0; y < y_limit; y++)
        for (int x = 0; x < 128; x++) n += dark(x, y);
    return n;
}

static void test_ttf(void) {
    mgui_font* f = mgui_font_open("sysroot/usr/share/fonts/DejaVuSans.ttf", 32);
    TEST("ttf", "load", f != 0);
    if (!f) return;
    int asc = mgui_font_ascent(f), h = mgui_font_height(f);
    TEST("ttf", "metrics", asc >= 28 && asc <= 32 && h >= 34 && h <= 42);
    int w = mgui_text_width(f, "Hello");
    TEST("ttf", "advance_width", w >= 70 && w <= 95);
    int base = 8 + asc; /* y of the baseline when drawing at y = 8 */
    mgui_canvas c = blank();
    mgui_draw_text(&c, f, 8, 8, "H", 0x000000);
    /* cap height is 23 px: two stems, the crossbar 12..14 px above the baseline */
    TEST("ttf", "glyph_H_shape", runs(base - 18) == 2 && runs(base - 13) == 1 && runs(base - 5) == 2 && runs(base + 3) == 0);
    int grey = 0;
    for (int i = 0; i < 128 * 96; i++) {
        unsigned v = g_img[i] & 0xFF;
        grey += v > 20 && v < 235;
    }
    TEST("ttf", "antialiased_edges", grey > 10);
    c = blank();
    mgui_draw_text(&c, f, 8, 8, "O", 0x000000);
    /* the x-height snap makes the glyph about 3% taller: the top stroke is at 23..24 px */
    TEST("ttf", "glyph_O_curves", runs(base - 11) == 2 && runs(base - 23) == 1);
    /* U+00C5 (composite in DejaVu: A + ring) via UTF-8: ink above the cap height */
    c = blank();
    mgui_draw_text(&c, f, 8, 8, "A", 0x000000);
    int plain = dark_rows_above(base - 24);
    c = blank();
    mgui_draw_text(&c, f, 8, 8, "\xC3\x85", 0x000000);
    int ring = dark_rows_above(base - 24);
    TEST("ttf", "utf8_composite_glyph", plain == 0 && ring > 10);
}

/* ---- password hashing (libc/src/crypt.c) */
static int hexeq(const uint8_t* b, size_t n, const char* hex) {
    char buf[200];
    for (size_t i = 0; i < n; i++) sprintf(buf + 2 * i, "%02x", b[i]);
    return !strcmp(buf, hex);
}

static void test_crypt(void) {
    uint8_t d[32];
    mos_sha256("abc", 3, d);
    TEST("crypt", "sha256_abc", hexeq(d, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    mos_sha256("", 0, d);
    TEST("crypt", "sha256_empty", hexeq(d, 32, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    static char million[1000000];
    memset(million, 'a', sizeof million);
    mos_sha256(million, sizeof million, d);
    TEST("crypt", "sha256_million_a", hexeq(d, 32, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    /* RFC 4231 test case 2 */
    mos_hmac_sha256("Jefe", 4, "what do ya want for nothing?", 28, d);
    TEST("crypt", "hmac_sha256_rfc4231", hexeq(d, 32, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
    /* PBKDF2-HMAC-SHA256 ("password", "salt") vectors */
    mos_pbkdf2_sha256("password", 8, "salt", 4, 1, d, 32);
    int ok = hexeq(d, 32, "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
    mos_pbkdf2_sha256("password", 8, "salt", 4, 2, d, 32);
    ok = ok && hexeq(d, 32, "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43");
    mos_pbkdf2_sha256("password", 8, "salt", 4, 4096, d, 32);
    ok = ok && hexeq(d, 32, "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");
    TEST("crypt", "pbkdf2_sha256_vectors", ok);
    /* a hash produced by Python's hashlib (the build's tools/mkshadow.py uses the same) */
    const char* py = "$pbkdf2-sha256$1000$00112233445566778899aabbccddeeff$"
                     "bf9a120475d43d60db65963de30ddee249fe178f1c4cb2679767408011b720c0";
    TEST("crypt", "matches_python_hashlib", mos_crypt_check("mos-secret", py) && !mos_crypt_check("mos-secreT", py));
    uint8_t salt[16] = {1, 2, 3};
    char stored[200];
    strcpy(stored, mos_crypt_new("hunter2", salt));
    TEST("crypt", "new_hash_roundtrip", mos_crypt_check("hunter2", stored) && !mos_crypt_check("hunter3", stored) &&
                                           !mos_crypt_check("hunter2", "x") && !mos_crypt_check("hunter2", ""));
}

int main(void) {
    test_format();
    test_crypt();
    test_ttf();
    test_mosfs();
    test_journal_basics();
    test_crash(0);
    test_crash(1);
    return g_failed ? 1 : 0;
}
