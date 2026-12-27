/* fsxtool: run the MOS foreign file system drivers (FAT, ext2/3/4, NTFS) on an image
 * file on the host. Used by tests/fsx_test.sh with mkfs/fsck from the host as oracles.
 *
 *   fsxtool IMAGE[@OFFSET] COMMAND [ARGS]
 *     info | ls PATH | cat PATH | stat PATH | put HOSTFILE PATH | write PATH TEXT |
 *     append PATH TEXT | mkdir PATH | rm PATH | rmdir PATH | mv FROM TO | truncate PATH LEN |
 *     tree PATH | stress N   (create, grow, shrink and delete N files with checks) |
 *     open-unlink PATH       (unlink while "open", then release) |
 *     many DIR N | check-many DIR N | pwrite PATH OFFSET TEXT |
 *     ro ...                 (prefix: mount read-only) */
#include "fsx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <mos/syscall.h>

static FILE* g_img;
static uint64_t g_off;
static uint64_t g_busy = ~0ull;

static int img_read(void* ctx, uint64_t s, uint32_t n, void* buf) {
    (void)ctx;
    if (fseeko(g_img, (off_t)(g_off + s * 512), SEEK_SET)) return -MOS_EIO;
    return fread(buf, 512, n, g_img) == n ? 0 : -MOS_EIO;
}
static int img_write(void* ctx, uint64_t s, uint32_t n, const void* buf) {
    (void)ctx;
    if (fseeko(g_img, (off_t)(g_off + s * 512), SEEK_SET)) return -MOS_EIO;
    return fwrite(buf, 512, n, g_img) == n ? 0 : -MOS_EIO;
}
static uint64_t img_now(void* ctx) {
    (void)ctx;
    return (uint64_t)time(0);
}
static int img_in_use(void* ctx, uint64_t ino) {
    (void)ctx;
    return ino == g_busy;
}

static fsx_volume V;
static int g_mounted;

/* A failed operation still unmounts cleanly, as the OS would after a failed call. */
static void die(const char* what, int r) {
    fprintf(stderr, "fsxtool: %s: error %d\n", what, r);
    if (g_mounted) {
        g_mounted = 0;
        fsx_unmount(&V);
    }
    exit(1);
}

static int64_t file_size(uint64_t ino) {
    fsx_stat st;
    int r = V.ops->getattr(V.fs, ino, &st);
    return r ? r : (int64_t)st.size;
}

static void do_ls(const char* path, int recurse, int depth) {
    uint64_t ino;
    int r = fsx_lookup(&V, path, &ino);
    if (r) die(path, r);
    uint64_t cookie = 0;
    fsx_dirent de;
    while ((r = V.ops->readdir(V.fs, ino, &cookie, &de)) == 1) {
        fsx_stat st;
        V.ops->getattr(V.fs, de.ino, &st);
        printf("%*s%c %06o %10llu %s\n", depth * 2, "", (st.mode & FSX_IFMT) == FSX_IFDIR ? 'd'
                                                   : (st.mode & FSX_IFMT) == FSX_IFLNK ? 'l' : '-',
               st.mode & 07777, (unsigned long long)st.size, de.name);
        if (recurse && (st.mode & FSX_IFMT) == FSX_IFDIR) {
            char sub[2048];
            snprintf(sub, sizeof sub, "%s/%s", strcmp(path, "/") ? path : "", de.name);
            do_ls(sub, 1, depth + 1);
        }
    }
    if (r < 0) die("readdir", r);
}

static void put_buf(const char* path, const void* data, size_t n, int append) {
    uint64_t ino;
    int r = fsx_lookup(&V, path, &ino);
    if (r == -MOS_ENOENT) r = fsx_create(&V, path, FSX_IFREG | 0644, &ino);
    if (r) die(path, r);
    uint64_t off = 0;
    if (append) off = (uint64_t)file_size(ino);
    else if ((r = V.ops->truncate(V.fs, ino, 0))) die("truncate", r);
    int64_t w = V.ops->write(V.fs, ino, off, data, n);
    if (w != (int64_t)n) die("write", (int)w);
}

static uint8_t* get_buf(const char* path, size_t* len) {
    uint64_t ino;
    int r = fsx_lookup(&V, path, &ino);
    if (r) die(path, r);
    int64_t sz = file_size(ino);
    if (sz < 0) die("stat", (int)sz);
    uint8_t* b = malloc((size_t)sz + 1);
    int64_t got = V.ops->read(V.fs, ino, 0, b, (size_t)sz);
    if (got != sz) die("read", (int)got);
    *len = (size_t)sz;
    return b;
}

static uint32_t rng = 12345;
static uint32_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

/* create, extend, rewrite, shrink and delete files; read everything back */
static void stress(int n) {
    int r;
    uint64_t ino;
    if ((r = fsx_create(&V, "/stress", FSX_IFDIR | 0755, &ino)) && r != -MOS_EEXIST) die("mkdir /stress", r);
    size_t* sizes = calloc((size_t)n, sizeof *sizes);
    uint8_t* buf = malloc(1 << 20);
    uint8_t* chk = malloc(1 << 20);
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < n; i++) {
            char p[128];
            snprintf(p, sizeof p, "/stress/File number %d with a long name.dat", i);
            size_t sz = rnd() % (round == 1 ? 300000 : 20000);
            for (size_t k = 0; k < sz; k++) buf[k] = (uint8_t)(k * 7 + i + round);
            put_buf(p, buf, sz, 0);
            sizes[i] = sz;
        }
        for (int i = 0; i < n; i++) {
            char p[128];
            snprintf(p, sizeof p, "/stress/File number %d with a long name.dat", i);
            size_t len;
            uint8_t* b = get_buf(p, &len);
            if (len != sizes[i]) die("size mismatch", (int)i);
            for (size_t k = 0; k < len; k++)
                if (b[k] != (uint8_t)(k * 7 + i + round)) die("data mismatch", (int)i);
            free(b);
        }
        for (int i = 0; i < n; i += 3) { /* delete every third, shrink every other */
            char p[128];
            snprintf(p, sizeof p, "/stress/File number %d with a long name.dat", i);
            if ((r = fsx_remove(&V, p, 0))) die("rm", r);
            if (i + 1 < n) {
                snprintf(p, sizeof p, "/stress/File number %d with a long name.dat", i + 1);
                if ((r = fsx_lookup(&V, p, &ino))) die(p, r);
                if ((r = V.ops->truncate(V.fs, ino, sizes[i + 1] / 2))) die("truncate", r);
                sizes[i + 1] /= 2;
            }
        }
        if (V.ops->sync(V.fs)) die("sync", -1);
    }
    /* rename a few into a subdirectory */
    if ((r = fsx_create(&V, "/stress/sub", FSX_IFDIR | 0755, &ino)) && r != -MOS_EEXIST) die("mkdir sub", r);
    for (int i = 1; i < n; i += 3) {
        char a[128], b[128];
        snprintf(a, sizeof a, "/stress/File number %d with a long name.dat", i);
        snprintf(b, sizeof b, "/stress/sub/moved-%d.bin", i);
        if ((r = fsx_rename(&V, a, b))) die("mv", r);
    }
    (void)chk;
    free(buf);
    free(chk);
    free(sizes);
    printf("stress ok\n");
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: fsxtool IMAGE[@OFFSET] [ro] COMMAND [ARGS]\n");
        return 2;
    }
    if (!strcmp(argv[1], "lznt1")) { /* fsxtool lznt1 IN OUT: decompress (no image) */
        FILE* in = fopen(argv[2], "rb");
        if (!in || argc < 4) return 2;
        static uint8_t ib[1 << 22], ob[1 << 22];
        size_t n = fread(ib, 1, sizeof ib, in);
        fclose(in);
        int got = fsx_lznt1_decompress(ib, n, ob, sizeof ob);
        if (got < 0) {
            fprintf(stderr, "lznt1: corrupt\n");
            return 1;
        }
        FILE* out = fopen(argv[3], "wb");
        if (!out) return 1;
        fwrite(ob, 1, (size_t)got, out);
        fclose(out);
        return 0;
    }
    char* at = strchr(argv[1], '@');
    if (at) {
        *at = 0;
        g_off = strtoull(at + 1, 0, 0);
    }
    int ai = 2, flags = 0;
    if (!strcmp(argv[ai], "ro")) flags = FSX_RDONLY, ai++;
    if (ai >= argc) return 2;
    const char* cmd = argv[ai++];
    g_img = fopen(argv[1], flags ? "rb" : "r+b");
    if (!g_img) {
        perror(argv[1]);
        return 1;
    }
    fseeko(g_img, 0, SEEK_END);
    fsx_dev d = {0, img_read, img_write, img_now, malloc, free, ((uint64_t)ftello(g_img) - g_off) / 512, img_in_use};
    int r = fsx_mount(&V, 0, &d, flags);
    if (r) die("mount", r);
    g_mounted = 1;
    if (!strcmp(cmd, "info")) {
        fsx_statfs sf;
        V.ops->statfs(V.fs, &sf);
        printf("%s label='%s' bsize=%u blocks=%llu free=%llu\n", sf.type, sf.label, sf.block_size,
               (unsigned long long)sf.blocks, (unsigned long long)sf.free_blocks);
    } else if (!strcmp(cmd, "ls") || !strcmp(cmd, "tree")) {
        do_ls(ai < argc ? argv[ai] : "/", !strcmp(cmd, "tree"), 0);
    } else if (!strcmp(cmd, "cat") && ai < argc) {
        size_t n;
        uint8_t* b = get_buf(argv[ai], &n);
        fwrite(b, 1, n, stdout);
        free(b);
    } else if (!strcmp(cmd, "stat") && ai < argc) {
        uint64_t ino;
        fsx_stat st;
        if ((r = fsx_lookup(&V, argv[ai], &ino)) || (r = V.ops->getattr(V.fs, ino, &st))) die(argv[ai], r);
        printf("ino=%llu mode=%o size=%llu links=%u uid=%u gid=%u mtime=%llu\n", (unsigned long long)st.ino,
               st.mode, (unsigned long long)st.size, st.links, st.uid, st.gid, (unsigned long long)st.mtime);
        if ((st.mode & FSX_IFMT) == FSX_IFLNK && V.ops->readlink) {
            char t[1024];
            int n = V.ops->readlink(V.fs, ino, t, sizeof t - 1);
            if (n >= 0) printf("-> %.*s\n", n, t);
        }
    } else if (!strcmp(cmd, "put") && ai + 1 < argc) {
        FILE* h = fopen(argv[ai], "rb");
        if (!h) {
            perror(argv[ai]);
            return 1;
        }
        fseek(h, 0, SEEK_END);
        long n = ftell(h);
        fseek(h, 0, SEEK_SET);
        uint8_t* b = malloc((size_t)n + 1);
        if (fread(b, 1, (size_t)n, h) != (size_t)n) return 1;
        fclose(h);
        put_buf(argv[ai + 1], b, (size_t)n, 0);
        free(b);
    } else if ((!strcmp(cmd, "write") || !strcmp(cmd, "append")) && ai + 1 < argc) {
        put_buf(argv[ai], argv[ai + 1], strlen(argv[ai + 1]), cmd[0] == 'a');
    } else if (!strcmp(cmd, "getfacl") && ai < argc) { /* one "TAG:ID:PERM" line per entry (numbers) */
        uint64_t ino;
        fsx_acl_entry e[FSX_ACL_MAX];
        if ((r = fsx_lookup(&V, argv[ai], &ino))) die(argv[ai], r);
        if (!V.ops->acl_get) die("getfacl", -MOS_EOPNOTSUPP);
        int n = V.ops->acl_get(V.fs, ino, e, FSX_ACL_MAX);
        if (n < 0) die("getfacl", n);
        for (int i = 0; i < n; i++) printf("%u:%u:%u\n", e[i].tag, e[i].id, e[i].perm);
    } else if (!strcmp(cmd, "setfacl") && ai + 1 < argc) { /* setfacl PATH MODE [TAG:ID:PERM..]; none: remove */
        uint64_t ino;
        fsx_acl_entry e[FSX_ACL_MAX];
        int n = 0;
        if ((r = fsx_lookup(&V, argv[ai], &ino))) die(argv[ai], r);
        if (!V.ops->acl_set) die("setfacl", -MOS_EOPNOTSUPP);
        uint32_t mode = (uint32_t)strtoul(argv[ai + 1], 0, 8);
        for (int i = ai + 2; i < argc && n < FSX_ACL_MAX; i++, n++) {
            unsigned t, id, p;
            if (sscanf(argv[i], "%u:%u:%u", &t, &id, &p) != 3) die("setfacl entry", -MOS_EINVAL);
            e[n].tag = (uint16_t)t;
            e[n].id = id;
            e[n].perm = (uint16_t)p;
        }
        if ((r = V.ops->acl_set(V.fs, ino, mode, e, n))) die("setfacl", r);
    } else if (!strcmp(cmd, "chmod") && ai + 1 < argc) {
        uint64_t ino;
        fsx_stat st;
        if ((r = fsx_lookup(&V, argv[ai], &ino)) || (r = V.ops->getattr(V.fs, ino, &st))) die(argv[ai], r);
        st.mode = (st.mode & FSX_IFMT) | (uint32_t)strtoul(argv[ai + 1], 0, 8);
        if ((r = V.ops->setattr(V.fs, ino, &st, FSX_SET_MODE))) die("chmod", r);
    } else if (!strcmp(cmd, "mkdir") && ai < argc) {
        uint64_t ino;
        if ((r = fsx_create(&V, argv[ai], FSX_IFDIR | 0755, &ino))) die("mkdir", r);
    } else if (!strcmp(cmd, "rm") && ai < argc) {
        if ((r = fsx_remove(&V, argv[ai], 0))) die("rm", r);
    } else if (!strcmp(cmd, "rmdir") && ai < argc) {
        if ((r = fsx_remove(&V, argv[ai], 1))) die("rmdir", r);
    } else if (!strcmp(cmd, "mv") && ai + 1 < argc) {
        if ((r = fsx_rename(&V, argv[ai], argv[ai + 1]))) die("mv", r);
    } else if (!strcmp(cmd, "truncate") && ai + 1 < argc) {
        uint64_t ino;
        if ((r = fsx_lookup(&V, argv[ai], &ino))) die(argv[ai], r);
        if ((r = V.ops->truncate(V.fs, ino, strtoull(argv[ai + 1], 0, 0)))) die("truncate", r);
    } else if ((!strcmp(cmd, "many") || !strcmp(cmd, "check-many")) && ai + 1 < argc) {
        /* many DIR N: N small files with long names (directory index splits);
         * check-many DIR N: all of them are found and hold the right text */
        int n = atoi(argv[ai + 1]);
        for (int i = 0; i < n; i++) {
            char p[512], t[64];
            snprintf(p, sizeof p, "%s/entry-%05d-padding-to-make-the-directory-grow-faster", argv[ai], i);
            snprintf(t, sizeof t, "file %d", i);
            if (cmd[0] == 'm') {
                put_buf(p, t, strlen(t), 0);
            } else {
                size_t len;
                uint8_t* b = get_buf(p, &len);
                if (len != strlen(t) || memcmp(b, t, len)) die("check-many mismatch", i);
                free(b);
            }
        }
        printf("%s ok\n", cmd);
    } else if (!strcmp(cmd, "rm-many") && ai + 2 < argc) {
        /* rm-many DIR N MOD: remove the "many" entries with i % MOD != 0 (MOD 0: all) in a
         * scrambled order, then check that the others are intact and the removed ones gone */
        int n = atoi(argv[ai + 1]), mod = atoi(argv[ai + 2]);
        for (int pass = 0; pass < 2; pass++)
            for (int j = 0; j < n; j++) {
                int i = pass ? j : (int)(((long long)j * 7919) % n);
                int keep = mod && i % mod == 0;
                char p[512], t[64];
                snprintf(p, sizeof p, "%s/entry-%05d-padding-to-make-the-directory-grow-faster", argv[ai], i);
                if (!pass) {
                    if (!keep && (r = fsx_remove(&V, p, 0)) && r != -MOS_ENOENT) die(p, r);
                    continue;
                }
                uint64_t ino;
                r = fsx_lookup(&V, p, &ino);
                if (!keep) {
                    if (r != -MOS_ENOENT) die("rm-many: still there", i);
                    continue;
                }
                if (r) die("rm-many: lost", i);
                snprintf(t, sizeof t, "file %d", i);
                size_t len;
                uint8_t* b = get_buf(p, &len);
                if (len != strlen(t) || memcmp(b, t, len)) die("rm-many mismatch", i);
                free(b);
            }
        printf("rm-many ok\n");
    } else if (!strcmp(cmd, "pwrite") && ai + 2 < argc) { /* pwrite PATH OFFSET TEXT (sparse) */
        uint64_t ino;
        r = fsx_lookup(&V, argv[ai], &ino);
        if (r == -MOS_ENOENT) r = fsx_create(&V, argv[ai], FSX_IFREG | 0644, &ino);
        if (r) die(argv[ai], r);
        size_t n = strlen(argv[ai + 2]);
        int64_t w = V.ops->write(V.fs, ino, strtoull(argv[ai + 1], 0, 0), argv[ai + 2], n);
        if (w != (int64_t)n) die("pwrite", (int)w);
    } else if (!strcmp(cmd, "stress") && ai < argc) {
        stress(atoi(argv[ai]));
    } else if (!strcmp(cmd, "open-unlink") && ai < argc) {
        uint64_t ino;
        if ((r = fsx_lookup(&V, argv[ai], &ino))) die(argv[ai], r);
        int64_t sz = file_size(ino);
        g_busy = ino;
        if ((r = fsx_remove(&V, argv[ai], 0))) die("rm", r);
        if (fsx_lookup(&V, argv[ai], &ino) != -MOS_ENOENT) die("still there", 0);
        uint8_t* b = malloc((size_t)sz + 1);
        int64_t got = V.ops->read(V.fs, g_busy, 0, b, (size_t)sz);
        if (got != sz) die("read after unlink", (int)got);
        free(b);
        uint64_t busy = g_busy;
        g_busy = ~0ull;
        if (V.ops->release && (r = V.ops->release(V.fs, busy))) die("release", r);
        printf("open-unlink ok (%lld bytes readable after unlink)\n", (long long)got);
    } else {
        fprintf(stderr, "fsxtool: bad command\n");
        return 2;
    }
    g_mounted = 0;
    r = fsx_unmount(&V);
    if (r) die("unmount", r);
    fclose(g_img);
    return 0;
}
