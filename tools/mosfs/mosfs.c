/* mosfs: host tool to create, inspect and populate MOSFS images.
 *
 *   mosfs mkfs   IMG SIZE_MB [LABEL]     create a new image
 *   mosfs info   IMG                      superblock summary
 *   mosfs ls     IMG [PATH]               list a directory
 *   mosfs cat    IMG PATH                 print a file
 *   mosfs put    IMG HOSTFILE PATH        copy a host file in (parents must exist)
 *   mosfs get    IMG PATH HOSTFILE        copy a file out
 *   mosfs mkdir  IMG PATH                 create a directory (with parents)
 *   mosfs rm     IMG PATH                 remove a file or empty directory
 *   mosfs import IMG HOSTDIR [PATH]       recursively copy a host directory tree in
 *   mosfs check  IMG                      consistency check (exit 1 on errors)
 *   mosfs chmod  IMG MODE PATH            set permission bits (octal, e.g. 4755)
 *   mosfs chown  IMG UID:GID PATH         set owner and group (numeric)
 * New files get mode 0755 if they are ELF executables or scripts (#!), else 0644;
 * directories 0755; owner root (0:0). Host permission bits are not copied.
 * Options: --offset BYTES  (MOSFS starts at that offset inside IMG, e.g. a disk image) */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#include "mosfs_core.h"

static FILE* g_img;
static long long g_offset;

static int dev_read(void* ctx, uint32_t b, void* buf) {
    (void)ctx;
    if (fseeko(g_img, g_offset + (off_t)b * MOSFS_BLOCK_SIZE, SEEK_SET)) return -MOS_EIO;
    size_t n = fread(buf, 1, MOSFS_BLOCK_SIZE, g_img);
    if (n < MOSFS_BLOCK_SIZE) memset((char*)buf + n, 0, MOSFS_BLOCK_SIZE - n);
    return 0;
}
static int dev_write(void* ctx, uint32_t b, const void* buf) {
    (void)ctx;
    if (fseeko(g_img, g_offset + (off_t)b * MOSFS_BLOCK_SIZE, SEEK_SET)) return -MOS_EIO;
    return fwrite(buf, 1, MOSFS_BLOCK_SIZE, g_img) == MOSFS_BLOCK_SIZE ? 0 : -MOS_EIO;
}
static uint64_t dev_now(void* ctx) {
    (void)ctx;
    const char* sde = getenv("SOURCE_DATE_EPOCH"); /* reproducible builds */
    return sde ? strtoull(sde, 0, 10) : (uint64_t)time(0);
}
static mosfs_dev g_dev = {0, dev_read, dev_write, dev_now, malloc, free, 0, 0, 0, 0};
static mosfs g_fs;

static void die(const char* what, int err) {
    fprintf(stderr, "mosfs: %s: error %d\n", what, -err);
    exit(1);
}

static void open_img(const char* path, int create) {
    g_img = fopen(path, create ? "w+b" : "r+b");
    if (!g_img) { perror(path); exit(1); }
}

static void mount_img(const char* path) {
    open_img(path, 0);
    int r = mosfs_mount(&g_fs, &g_dev);
    if (r) die("mount", r);
}

static int mkdir_p(const char* path) {
    char buf[512];
    strncpy(buf, path, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (char* p = buf + 1;; p++) {
        if (*p == '/' || *p == 0) {
            char c = *p;
            *p = 0;
            uint32_t ino;
            if (mosfs_lookup(&g_fs, buf, &ino) != 0) {
                int r = mosfs_create(&g_fs, buf, MOSFS_TYPE_DIR | 0755, &ino);
                if (r) return r;
            }
            *p = c;
            if (!c) break;
        }
    }
    return 0;
}

static int put_file(const char* host, const char* path) {
    FILE* f = fopen(host, "rb");
    if (!f) { perror(host); return -MOS_ENOENT; }
    uint32_t ino;
    if (mosfs_lookup(&g_fs, path, &ino) == 0) {
        int r = mosfs_truncate(&g_fs, ino, 0);
        if (r) { fclose(f); return r; }
    } else {
        unsigned char magic[4] = {0};
        size_t got = fread(magic, 1, 4, f);
        rewind(f);
        int exe = (got == 4 && !memcmp(magic, "\x7f" "ELF", 4)) || (got >= 2 && magic[0] == '#' && magic[1] == '!');
        int r = mosfs_create(&g_fs, path, MOSFS_TYPE_FILE | (exe ? 0755 : 0644), &ino);
        if (r) { fclose(f); return r; }
    }
    static char buf[1 << 16];
    uint64_t off = 0;
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        int64_t w = mosfs_write(&g_fs, ino, off, buf, n);
        if (w != (int64_t)n) { fclose(f); return w < 0 ? (int)w : -MOS_EIO; }
        off += n;
    }
    fclose(f);
    return 0;
}

static int import_dir(const char* host, const char* path) {
    DIR* d = opendir(host);
    if (!d) { perror(host); return -MOS_ENOENT; }
    int r = mkdir_p(path);
    struct dirent* e;
    while (!r && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char hp[1024], mp[512];
        snprintf(hp, sizeof hp, "%s/%s", host, e->d_name);
        snprintf(mp, sizeof mp, "%s%s%s", path, strcmp(path, "/") ? "/" : "", e->d_name);
        struct stat st;
        if (stat(hp, &st)) continue;
        if (S_ISDIR(st.st_mode)) r = import_dir(hp, mp);
        else if (S_ISREG(st.st_mode)) r = put_file(hp, mp);
        if (r) fprintf(stderr, "mosfs: import %s failed (%d)\n", hp, r);
    }
    closedir(d);
    return r;
}

static void report(void* ctx, const char* msg) {
    (void)ctx;
    printf("  problem: %s\n", msg);
}

int main(int argc, char** argv) {
    int ai = 1;
    while (ai + 1 < argc && !strcmp(argv[ai], "--offset")) {
        g_offset = strtoll(argv[ai + 1], 0, 0);
        ai += 2;
    }
    argc -= ai - 1;
    argv += ai - 1;
    if (argc < 3) {
        fprintf(stderr, "usage: mosfs [--offset N] mkfs|info|ls|cat|put|get|mkdir|rm|import|check|chmod|chown IMG ...\n");
        return 2;
    }
    const char* cmd = argv[1];
    const char* img = argv[2];
    int r = 0;
    if (!strcmp(cmd, "mkfs")) {
        if (argc < 4) return 2;
        uint32_t blocks = (uint32_t)(strtoull(argv[3], 0, 10) * 1024 * 1024 / MOSFS_BLOCK_SIZE);
        open_img(img, g_offset == 0);
        if (g_offset == 0 && ftruncate(fileno(g_img), (off_t)blocks * MOSFS_BLOCK_SIZE)) perror("truncate");
        r = mosfs_format(&g_dev, blocks, 0, argc > 4 ? argv[4] : "MOS");
        if (r) die("format", r);
        fclose(g_img);
        printf("mosfs: formatted %s: %u blocks\n", img, blocks);
        return 0;
    }
    mount_img(img);
    if (!strcmp(cmd, "info")) {
        mosfs_super* sb = &g_fs.sb;
        printf("label '%s' version %u\nblocks %u (free %u), inodes %u (free %u)\nlayout: ibitmap %u bbitmap %u itable %u data %u\nmounts %u\n",
               sb->label, sb->version, sb->total_blocks, sb->free_blocks, sb->inode_count, sb->free_inodes,
               sb->inode_bitmap_start, sb->block_bitmap_start, sb->inode_table_start, sb->data_start, sb->mount_count);
    } else if (!strcmp(cmd, "ls")) {
        uint32_t ino, cookie = 0;
        r = mosfs_lookup(&g_fs, argc > 3 ? argv[3] : "/", &ino);
        mosfs_dirent e;
        while (!r && mosfs_readdir(&g_fs, ino, &cookie, &e) == 1) {
            mosfs_inode in;
            mosfs_read_inode(&g_fs, e.inode, &in);
            printf("%c %04o %5u:%-5u %10llu %s\n", e.type == MOS_FT_DIR ? 'd' : '-', in.mode & 07777, in.uid, in.gid,
                   (unsigned long long)in.size, e.name);
        }
    } else if (!strcmp(cmd, "cat") && argc > 3) {
        uint32_t ino;
        r = mosfs_lookup(&g_fs, argv[3], &ino);
        char buf[4096];
        uint64_t off = 0;
        int64_t n;
        while (!r && (n = mosfs_read(&g_fs, ino, off, buf, sizeof buf)) > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
            off += (uint64_t)n;
        }
    } else if (!strcmp(cmd, "put") && argc > 4) {
        r = put_file(argv[3], argv[4]);
    } else if (!strcmp(cmd, "get") && argc > 4) {
        uint32_t ino;
        r = mosfs_lookup(&g_fs, argv[3], &ino);
        FILE* out = r ? 0 : fopen(argv[4], "wb");
        char buf[4096];
        uint64_t off = 0;
        int64_t n;
        while (out && (n = mosfs_read(&g_fs, ino, off, buf, sizeof buf)) > 0) {
            fwrite(buf, 1, (size_t)n, out);
            off += (uint64_t)n;
        }
        if (out) fclose(out);
    } else if (!strcmp(cmd, "mkdir") && argc > 3) {
        r = mkdir_p(argv[3]);
    } else if (!strcmp(cmd, "rm") && argc > 3) {
        r = mosfs_unlink(&g_fs, argv[3]);
        if (r == -MOS_EISDIR) r = mosfs_rmdir(&g_fs, argv[3]);
    } else if (!strcmp(cmd, "import") && argc > 3) {
        r = import_dir(argv[3], argc > 4 ? argv[4] : "/");
    } else if ((!strcmp(cmd, "chmod") || !strcmp(cmd, "chown")) && argc > 4) {
        uint32_t ino;
        mosfs_inode in;
        r = mosfs_lookup(&g_fs, argv[4], &ino);
        if (!r) r = mosfs_read_inode(&g_fs, ino, &in);
        if (!r && !strcmp(cmd, "chmod")) {
            in.mode = (uint16_t)((in.mode & MOSFS_TYPE_MASK) | (strtoul(argv[3], 0, 8) & MOSFS_PERM_MASK));
        } else if (!r) {
            char* colon = strchr(argv[3], ':');
            in.uid = (uint16_t)strtoul(argv[3], 0, 10);
            if (colon) in.gid = (uint16_t)strtoul(colon + 1, 0, 10);
        }
        if (!r) r = mosfs_write_inode(&g_fs, ino, &in);
    } else if (!strcmp(cmd, "check")) {
        int n = mosfs_check(&g_fs, report, 0);
        printf("mosfs: journal replayed %lu transaction(s), %d problem(s)\n", (unsigned long)g_fs.replayed, n);
        if (n) r = 1;
    } else {
        fprintf(stderr, "mosfs: unknown command or missing arguments\n");
        r = 2;
    }
    mosfs_unmount(&g_fs);
    fclose(g_img);
    if (r < 0) die(cmd, r);
    return r;
}
