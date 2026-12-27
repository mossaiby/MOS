/* Account utilities (argv[0] selects): login su passwd id whoami useradd userdel groupadd groupdel faillock
 *
 *   login            console login: user name, password, then the user's shell
 *   su [-] [USER] [-c CMD]   run a shell (or CMD) as USER (default root); setuid root
 *   passwd [USER]    change a password (root may change any without the old one); setuid root
 *   id [USER]        user, group and supplementary group ids
 *   whoami           effective user name
 *   useradd [-m] [-d HOME] [-s SHELL] [-g GROUP] [-G GROUP,...] [-c COMMENT] [-u UID] NAME
 *                    add an account (no password until passwd NAME; -m makes the home directory)
 *   userdel [-r] NAME   remove an account and its group memberships (-r: and its home directory)
 *   groupadd [-g GID] NAME, groupdel NAME   add or remove a group
 *   faillock [--user USER] [--reset]   show (or clear) failed-login counts and lock-outs
 *
 * Passwords live in /etc/shadow (mode 0600) as PBKDF2-HMAC-SHA256 hashes (mos/crypt.h).
 * After repeated failed passwords an account is locked for a while (mos/faillock.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <grp.h>
#include <shadow.h>
#include <crypt.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <dirent.h>
#include <mos/mos.h>
#include <mos/faillock.h>

extern char** environ;

/* Read a line from the terminal; without echo for passwords (raw mode, own line editing). */
static int read_line(const char* prompt, char* buf, size_t n, int echo) {
    fputs(prompt, stdout);
    fflush(stdout);
    if (echo) {
        if (!fgets(buf, (int)n, stdin)) return -1;
        buf[strcspn(buf, "\r\n")] = 0;
        return 0;
    }
    int was_raw = mos_ioctl(0, MOS_TTY_GET_RAW, 0) == 1;
    mos_ioctl(0, MOS_TTY_SET_RAW, 1);
    size_t len = 0;
    int r = 0;
    for (;;) {
        char c;
        if (read(0, &c, 1) != 1) { r = -1; break; }
        if (c == '\r' || c == '\n') break;
        if (c == 3) { r = -1; break; }                  /* ^C */
        if ((c == 8 || c == 127) && len) { len--; continue; }
        if ((unsigned char)c >= 32 && len + 1 < n) buf[len++] = c;
    }
    buf[len] = 0;
    if (!was_raw) mos_ioctl(0, MOS_TTY_SET_RAW, 0);
    fputs("\n", stdout);
    return r;
}

static int password_ok(const char* user, const char* password) {
    struct spwd* sp = getspnam(user);
    return sp && mos_crypt_check(password, sp->sp_pwdp);
}

/* Check a password with lock-out: 1 if correct, 0 if wrong, -1 if the account is locked
 * (the message is printed here; a locked account is refused even with the right password). */
static int authenticate(const char* prog, const char* user, const char* password) {
    long left = mos_faillock_locked(user);
    if (left) {
        if (left < 0) fprintf(stderr, "%s: account %s is locked: too many failed logins (faillock --reset)\n", prog, user);
        else fprintf(stderr, "%s: account %s is locked: too many failed logins; try again in %ld seconds\n", prog, user, left);
        return -1;
    }
    int ok = password_ok(user, password);
    mos_faillock_record(user, ok);
    return ok;
}

static void wipe(char* s, size_t n) {
    volatile char* p = s;
    while (n--) *p++ = 0;
}

/* Become `pw`: groups, gid, uid (in this order: setuid drops the right to change the rest). */
static int become(const struct passwd* pw) {
    if (initgroups(pw->pw_name, pw->pw_gid) || setgid(pw->pw_gid) || setuid(pw->pw_uid)) {
        perror("cannot change user");
        return -1;
    }
    return 0;
}

static void session_env(const struct passwd* pw) {
    setenv("HOME", pw->pw_dir, 1);
    setenv("USER", pw->pw_name, 1);
    setenv("LOGNAME", pw->pw_name, 1);
    setenv("SHELL", pw->pw_shell, 1);
    if (!getenv("PATH")) setenv("PATH", "/bin:/usr/bin", 1);
}

static int login_main(void) {
    char user[64], password[128];
    mos_ioctl(0, MOS_TTY_SET_CTTY, 0); /* started by init: the console belongs to this session */
    for (;;) {
        if (read_line("\nMOS login: ", user, sizeof user, 1) < 0) return 1;
        if (!user[0]) continue;
        if (read_line("Password: ", password, sizeof password, 0) < 0) continue;
        struct passwd* pw = getpwnam(user);
        int ok = pw ? authenticate("login", user, password) : 0;
        wipe(password, sizeof password);
        if (ok <= 0) {
            mos_sleep_ms(1000); /* slow down guessing */
            if (!ok) printf("Login incorrect\n");
            continue;
        }
        struct passwd copy = *pw;
        static char name[64], dir[128], shell[128];
        strncpy(name, pw->pw_name, sizeof name - 1);
        strncpy(dir, pw->pw_dir, sizeof dir - 1);
        strncpy(shell, pw->pw_shell, sizeof shell - 1);
        copy.pw_name = name;
        copy.pw_dir = dir;
        copy.pw_shell = shell;
        if (become(&copy)) return 1;
        if (chdir(dir)) chdir("/");
        session_env(&copy);
        FILE* motd = fopen("/etc/motd", "r");
        if (motd) {
            char line[256];
            while (fgets(line, sizeof line, motd)) fputs(line, stdout);
            fclose(motd);
        }
        char* argv[] = {(char*)"sh", 0};
        execve(shell[0] ? shell : "/bin/sh", argv, environ);
        perror(shell);
        return 1;
    }
}

static int su_main(int argc, char** argv) {
    const char* target = "root";
    const char* cmd = 0;
    int login_env = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-") || !strcmp(argv[i], "-l")) login_env = 1;
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) cmd = argv[++i];
        else target = argv[i];
    }
    struct passwd* pw = getpwnam(target);
    if (!pw) { fprintf(stderr, "su: unknown user %s\n", target); return 1; }
    static struct passwd copy;
    static char name[64], dir[128], shell[128];
    copy = *pw;
    strncpy(name, pw->pw_name, sizeof name - 1);
    strncpy(dir, pw->pw_dir, sizeof dir - 1);
    strncpy(shell, pw->pw_shell, sizeof shell - 1);
    copy.pw_name = name; copy.pw_dir = dir; copy.pw_shell = shell;
    if (getuid() != 0) { /* the real user must know the target's password */
        char password[128];
        if (read_line("Password: ", password, sizeof password, 0) < 0) return 1;
        int ok = authenticate("su", name, password);
        wipe(password, sizeof password);
        if (ok <= 0) {
            mos_sleep_ms(1000);
            if (!ok) fprintf(stderr, "su: authentication failure\n");
            return 1;
        }
    }
    if (become(&copy)) return 1;
    if (login_env) {
        session_env(&copy);
        if (chdir(dir)) chdir("/");
    } else {
        setenv("USER", name, 1);
        setenv("HOME", dir, 1);
    }
    char* sargv[4] = {(char*)"sh", 0, 0, 0};
    if (cmd) { sargv[1] = (char*)"-c"; sargv[2] = (char*)cmd; }
    execve(shell[0] ? shell : "/bin/sh", sargv, environ);
    perror(shell);
    return 1;
}

/* ---- the account files: /etc/passwd, /etc/group and /etc/shadow, one "name:..." line each */

#define LINE_MAX_ACC 1024

static int first_field_is(const char* line, const char* name) {
    size_t n = strlen(name);
    return !strncmp(line, name, n) && line[n] == ':';
}

/* Called for every line kept (without its newline); may rewrite it in place (capacity LINE_MAX_ACC). */
typedef void (*line_edit_fn)(char* line, void* ctx);

/* Rewrite `path` atomically (PATH.new, then rename), keeping its mode. The line of `name` is
 * replaced by `repl`, or dropped when `repl` is NULL; with `append`, `repl` is added when no line
 * has that name. `name` NULL only passes the lines through `edit`. Returns 0 or -1. */
static int db_rewrite(const char* path, const char* name, const char* repl, int append, line_edit_fn edit, void* ctx) {
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    struct stat st;
    mode_t mode = stat(path, &st) == 0 ? (st.st_mode & 07777) : 0644;
    FILE* in = fopen(path, "r");
    if (!in) { perror(path); return -1; }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    FILE* out = fd >= 0 ? fdopen(fd, "w") : 0;
    if (!out) { perror(tmp); fclose(in); if (fd >= 0) close(fd); return -1; }
    static char line[LINE_MAX_ACC];
    int found = 0;
    while (fgets(line, sizeof line, in)) {
        line[strcspn(line, "\n")] = 0;
        if (name && first_field_is(line, name)) {
            found = 1;
            if (repl) fprintf(out, "%s\n", repl);
            continue;
        }
        if (edit) edit(line, ctx);
        fprintf(out, "%s\n", line);
    }
    if (name && repl && append && !found) fprintf(out, "%s\n", repl);
    fclose(in);
    if (fclose(out)) { perror(tmp); unlink(tmp); return -1; }
    if (rename(tmp, path)) { perror(path); unlink(tmp); return -1; }
    return 0;
}

/* Replace (or add) the hash of `user` in /etc/shadow. */
static int write_shadow(const char* user, const char* hash) {
    char line[LINE_MAX_ACC];
    snprintf(line, sizeof line, "%s:%s:", user, hash);
    return db_rewrite("/etc/shadow", user, line, 1, 0, 0);
}

static int passwd_main(int argc, char** argv) {
    uid_t real = getuid();
    struct passwd* me = getpwuid(real);
    static char user[64];
    if (argc > 1) strncpy(user, argv[1], sizeof user - 1);
    else if (me) strncpy(user, me->pw_name, sizeof user - 1);
    struct passwd* pw = getpwnam(user);
    if (!pw) { fprintf(stderr, "passwd: unknown user %s\n", user); return 1; }
    if (real != 0 && pw->pw_uid != real) {
        fprintf(stderr, "passwd: you may only change your own password\n");
        return 1;
    }
    printf("Changing password for %s\n", user);
    char cur[128], p1[128], p2[128];
    if (real != 0) {
        if (read_line("Current password: ", cur, sizeof cur, 0) < 0) return 1;
        int ok = authenticate("passwd", user, cur);
        wipe(cur, sizeof cur);
        if (ok <= 0) {
            mos_sleep_ms(1000);
            if (!ok) fprintf(stderr, "passwd: authentication failure\n");
            return 1;
        }
    }
    if (read_line("New password: ", p1, sizeof p1, 0) < 0 || read_line("Retype new password: ", p2, sizeof p2, 0) < 0)
        return 1;
    if (strcmp(p1, p2)) { fprintf(stderr, "passwd: passwords do not match\n"); return 1; }
    if (strlen(p1) < 4) { fprintf(stderr, "passwd: password too short (minimum 4 characters)\n"); return 1; }
    uint8_t salt[16];
    getrandom(salt, sizeof salt, 0);
    char* hash = mos_crypt_new(p1, salt);
    wipe(p1, sizeof p1);
    wipe(p2, sizeof p2);
    if (!hash || write_shadow(user, hash)) return 1;
    printf("passwd: password updated\n");
    return 0;
}

/* ---- useradd, userdel, groupadd, groupdel (root only) */

static int need_root(const char* prog) {
    if (getuid() == 0 && geteuid() == 0) return 0;
    fprintf(stderr, "%s: only root may change accounts\n", prog);
    return -1;
}

/* Account and group names: a lower-case letter or '_', then letters, digits, '_' or '-'; up to 31. */
static int valid_name(const char* s) {
    if (!s || !*s || strlen(s) > 31) return 0;
    if (!((*s >= 'a' && *s <= 'z') || *s == '_')) return 0;
    for (const char* p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) return 0;
    return 1;
}

/* A field of a passwd line: no ':' or newline. */
static int valid_field(const char* s) { return s && !strpbrk(s, ":\n"); }

/* The smallest unused id at or above `lo` in the third field of `path` (passwd and group). */
static unsigned next_id(const char* path, unsigned lo) {
    FILE* f = fopen(path, "r");
    unsigned next = lo;
    if (!f) return next;
    char line[LINE_MAX_ACC];
    while (fgets(line, sizeof line, f)) {
        char* p = strchr(line, ':');
        if (p) p = strchr(p + 1, ':');
        if (!p) continue;
        unsigned id = (unsigned)strtoul(p + 1, 0, 10);
        if (id >= next && id < 60000) next = id + 1;
    }
    fclose(f);
    return next;
}

/* A group given as a name or a number. Returns 0 and its id, or -1. */
static int lookup_group(const char* s, gid_t* gid) {
    struct group* g = getgrnam(s);
    if (!g && *s >= '0' && *s <= '9') {
        char* end;
        unsigned long v = strtoul(s, &end, 10);
        if (!*end) g = getgrgid((gid_t)v);
    }
    if (!g) return -1;
    *gid = g->gr_gid;
    return 0;
}

static int in_list(const char* csv, const char* name) {
    size_t n = strlen(name);
    for (const char* p = csv; p && *p;) {
        const char* e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !strncmp(p, name, n)) return 1;
        p = e ? e + 1 : 0;
    }
    return 0;
}

/* /etc/group member lists: take `user` out of every group, then add it to the groups in `add`. */
struct member_edit { const char* user; const char* add; };

static void edit_members(char* line, void* ctx) {
    struct member_edit* m = (struct member_edit*)ctx;
    char* f[4];
    char* p = line;
    for (int i = 0; i < 3; i++) {
        f[i] = p;
        p = strchr(p, ':');
        if (!p) return;              /* not a group line: keep it */
        *p++ = 0;
    }
    f[3] = p;
    char out[LINE_MAX_ACC];
    int n = snprintf(out, sizeof out, "%s:%s:%s:", f[0], f[1], f[2]);
    int first = 1;
    for (char* tok = f[3]; tok && *tok;) {
        char* e = strchr(tok, ',');
        if (e) *e = 0;
        if (*tok && strcmp(tok, m->user)) {
            n += snprintf(out + n, sizeof out - (size_t)n, "%s%s", first ? "" : ",", tok);
            first = 0;
        }
        tok = e ? e + 1 : 0;
    }
    if (m->add && in_list(m->add, f[0])) snprintf(out + n, sizeof out - (size_t)n, "%s%s", first ? "" : ",", m->user);
    memcpy(line, out, sizeof out);
}

/* Remove a directory tree (entries by their type: a link is removed, not followed). */
static int remove_tree(const char* path) {
    DIR* d = opendir(path);
    if (!d) return unlink(path);
    struct dirent* e;
    int r = 0;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char sub[512];
        snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
        if (e->d_type == DT_DIR) r |= remove_tree(sub);
        else if (unlink(sub)) { perror(sub); r = -1; }
    }
    closedir(d);
    if (rmdir(path)) { perror(path); r = -1; }
    return r;
}

static int useradd_main(int argc, char** argv) {
    const char *dir = 0, *shell = "/bin/sh", *group = 0, *groups = 0, *comment = "", *uid_s = 0, *name = 0;
    int make_home = 0;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (!strcmp(a, "-m")) make_home = 1;
        else if (!strcmp(a, "-d") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(a, "-s") && i + 1 < argc) shell = argv[++i];
        else if (!strcmp(a, "-g") && i + 1 < argc) group = argv[++i];
        else if (!strcmp(a, "-G") && i + 1 < argc) groups = argv[++i];
        else if (!strcmp(a, "-c") && i + 1 < argc) comment = argv[++i];
        else if (!strcmp(a, "-u") && i + 1 < argc) uid_s = argv[++i];
        else if (a[0] != '-' && !name) name = a;
        else name = 0, i = argc;
    }
    if (!name) {
        fputs("usage: useradd [-m] [-d HOME] [-s SHELL] [-g GROUP] [-G GROUP,...] [-c COMMENT] [-u UID] NAME\n", stderr);
        return 2;
    }
    if (need_root("useradd")) return 1;
    if (!valid_name(name)) { fprintf(stderr, "useradd: invalid user name '%s'\n", name); return 1; }
    if (getpwnam(name)) { fprintf(stderr, "useradd: user %s already exists\n", name); return 1; }
    char home[160];
    snprintf(home, sizeof home, "%s%s", dir ? "" : "/home/", dir ? dir : name);
    if (home[0] != '/' || !valid_field(home) || !valid_field(shell) || !valid_field(comment)) {
        fputs("useradd: invalid home, shell or comment\n", stderr);
        return 1;
    }
    gid_t gid = 100;
    if (group ? lookup_group(group, &gid) : lookup_group("users", &gid)) {
        if (group) { fprintf(stderr, "useradd: unknown group %s\n", group); return 1; }
        gid = 100;
    }
    if (groups) {
        char copy[256];
        snprintf(copy, sizeof copy, "%s", groups);
        for (char* g = strtok(copy, ","); g; g = strtok(0, ",")) {
            if (!getgrnam(g)) { fprintf(stderr, "useradd: unknown group %s\n", g); return 1; }
        }
    }
    uid_t uid;
    if (uid_s) {
        char* end;
        unsigned long v = strtoul(uid_s, &end, 10);
        if (*end || !*uid_s || v >= 60000) { fprintf(stderr, "useradd: invalid user id '%s'\n", uid_s); return 1; }
        uid = (uid_t)v;
        if (getpwuid(uid)) { fprintf(stderr, "useradd: user id %u is in use\n", (unsigned)uid); return 1; }
    } else {
        uid = next_id("/etc/passwd", 1000);
    }
    char line[LINE_MAX_ACC];
    snprintf(line, sizeof line, "%s:x:%u:%u:%s:%s:%s", name, (unsigned)uid, (unsigned)gid, comment, home, shell);
    if (db_rewrite("/etc/passwd", name, line, 1, 0, 0)) return 1;
    snprintf(line, sizeof line, "%s:!:", name); /* no password yet: passwd NAME sets one */
    if (db_rewrite("/etc/shadow", name, line, 1, 0, 0)) return 1;
    if (groups) {
        struct member_edit m = {name, groups};
        if (db_rewrite("/etc/group", 0, 0, 0, edit_members, &m)) return 1;
    }
    if (make_home) {
        if (mkdir(home, 0750) && errno != EEXIST) { perror(home); return 1; }
        if (chown(home, uid, gid)) { perror(home); return 1; }
    }
    return 0;
}

static int userdel_main(int argc, char** argv) {
    int remove_home = 0;
    const char* name = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-r")) remove_home = 1;
        else if (argv[i][0] != '-' && !name) name = argv[i];
        else { name = 0; break; }
    }
    if (!name) { fputs("usage: userdel [-r] NAME\n", stderr); return 2; }
    if (need_root("userdel")) return 1;
    struct passwd* pw = getpwnam(name);
    if (!pw) { fprintf(stderr, "userdel: unknown user %s\n", name); return 1; }
    if (pw->pw_uid == 0) { fputs("userdel: will not remove the superuser\n", stderr); return 1; }
    char home[160];
    snprintf(home, sizeof home, "%s", pw->pw_dir);
    if (db_rewrite("/etc/passwd", name, 0, 0, 0, 0)) return 1;
    if (db_rewrite("/etc/shadow", name, 0, 0, 0, 0)) return 1;
    struct member_edit m = {name, 0};
    if (db_rewrite("/etc/group", 0, 0, 0, edit_members, &m)) return 1;
    if (remove_home) {
        if (home[0] != '/' || !strcmp(home, "/") || !strncmp(home, "/..", 3)) {
            fprintf(stderr, "userdel: not removing home directory '%s'\n", home);
            return 1;
        }
        if (remove_tree(home) && errno != ENOENT) return 1;
    }
    return 0;
}

static int groupadd_main(int argc, char** argv) {
    const char *name = 0, *gid_s = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-g") && i + 1 < argc) gid_s = argv[++i];
        else if (argv[i][0] != '-' && !name) name = argv[i];
        else { name = 0; break; }
    }
    if (!name) { fputs("usage: groupadd [-g GID] NAME\n", stderr); return 2; }
    if (need_root("groupadd")) return 1;
    if (!valid_name(name)) { fprintf(stderr, "groupadd: invalid group name '%s'\n", name); return 1; }
    if (getgrnam(name)) { fprintf(stderr, "groupadd: group %s already exists\n", name); return 1; }
    gid_t gid;
    if (gid_s) {
        char* end;
        unsigned long v = strtoul(gid_s, &end, 10);
        if (*end || !*gid_s || v >= 60000) { fprintf(stderr, "groupadd: invalid group id '%s'\n", gid_s); return 1; }
        gid = (gid_t)v;
        if (getgrgid(gid)) { fprintf(stderr, "groupadd: group id %u is in use\n", (unsigned)gid); return 1; }
    } else {
        gid = next_id("/etc/group", 1000);
    }
    char line[LINE_MAX_ACC];
    snprintf(line, sizeof line, "%s:x:%u:", name, (unsigned)gid);
    return db_rewrite("/etc/group", name, line, 1, 0, 0) ? 1 : 0;
}

static int groupdel_main(int argc, char** argv) {
    if (argc != 2 || argv[1][0] == '-') { fputs("usage: groupdel NAME\n", stderr); return 2; }
    if (need_root("groupdel")) return 1;
    const char* name = argv[1];
    struct group* g = getgrnam(name);
    if (!g) { fprintf(stderr, "groupdel: unknown group %s\n", name); return 1; }
    gid_t gid = g->gr_gid;
    if (gid == 0) { fputs("groupdel: will not remove the root group\n", stderr); return 1; }
    setpwent();
    for (struct passwd* pw; (pw = getpwent());) {
        if (pw->pw_gid == gid) {
            fprintf(stderr, "groupdel: group %s is the primary group of %s\n", name, pw->pw_name);
            endpwent();
            return 1;
        }
    }
    endpwent();
    return db_rewrite("/etc/group", name, 0, 0, 0, 0) ? 1 : 0;
}

static const char* user_name(uid_t uid) {
    struct passwd* p = getpwuid(uid);
    static char buf[64];
    if (p) strncpy(buf, p->pw_name, sizeof buf - 1);
    else snprintf(buf, sizeof buf, "%u", (unsigned)uid);
    return buf;
}

static const char* group_name(gid_t gid) {
    struct group* g = getgrgid(gid);
    static char buf[64];
    if (g) strncpy(buf, g->gr_name, sizeof buf - 1);
    else snprintf(buf, sizeof buf, "%u", (unsigned)gid);
    return buf;
}

static int id_main(int argc, char** argv) {
    uid_t uid, euid;
    gid_t gid, egid, groups[MOS_NGROUPS];
    int n;
    if (argc > 1) {
        struct passwd* pw = getpwnam(argv[1]);
        if (!pw) { fprintf(stderr, "id: unknown user %s\n", argv[1]); return 1; }
        static char name[64];
        strncpy(name, pw->pw_name, sizeof name - 1);
        uid = euid = pw->pw_uid;
        gid = egid = pw->pw_gid;
        n = MOS_NGROUPS;
        getgrouplist(name, gid, groups, &n);
        if (n > MOS_NGROUPS) n = MOS_NGROUPS;
    } else {
        uid = getuid(); euid = geteuid(); gid = getgid(); egid = getegid();
        n = getgroups(MOS_NGROUPS, groups);
        if (n < 0) n = 0;
    }
    printf("uid=%u(%s) gid=%u(%s)", (unsigned)uid, user_name(uid), (unsigned)gid, group_name(gid));
    if (euid != uid) printf(" euid=%u(%s)", (unsigned)euid, user_name(euid));
    if (egid != gid) printf(" egid=%u(%s)", (unsigned)egid, group_name(egid));
    if (n > 0) {
        printf(" groups=");
        for (int i = 0; i < n; i++) printf("%s%u(%s)", i ? "," : "", (unsigned)groups[i], group_name(groups[i]));
    }
    printf("\n");
    return 0;
}

/* ---- faillock: failed-login counts (root; the counts live in a root-only directory) */

static void faillock_show(const char* user) {
    mos_faillock_state s;
    if (mos_faillock_get(user, &s)) { fprintf(stderr, "faillock: %s: %s\n", user, strerror(errno)); return; }
    long left = mos_faillock_locked(user);
    printf("%-12s %d failure%s", user, s.failures, s.failures == 1 ? "" : "s");
    if (left < 0) printf(", locked until reset");
    else if (left > 0) printf(", locked for %ld s", left);
    printf("\n");
}

static int faillock_main(int argc, char** argv) {
    const char* user = 0;
    int reset = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--user") && i + 1 < argc) user = argv[++i];
        else if (!strcmp(argv[i], "--reset")) reset = 1;
        else { fprintf(stderr, "usage: faillock [--user USER] [--reset]\n"); return 2; }
    }
    if (user && !getpwnam(user)) { fprintf(stderr, "faillock: unknown user %s\n", user); return 1; }
    if (user) {
        if (reset && mos_faillock_reset(user)) { fprintf(stderr, "faillock: %s: %s\n", user, strerror(errno)); return 1; }
        if (!reset) faillock_show(user);
        return 0;
    }
    DIR* d = opendir(MOS_FAILLOCK_DIR);
    if (!d) {
        if (errno == ENOENT) return 0; /* nothing recorded yet */
        fprintf(stderr, "faillock: %s: %s\n", MOS_FAILLOCK_DIR, strerror(errno));
        return 1;
    }
    int rc = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (reset) { if (mos_faillock_reset(e->d_name)) rc = 1; }
        else faillock_show(e->d_name);
    }
    closedir(d);
    return rc;
}

int main(int argc, char** argv) {
    const char* n = strrchr(argv[0], '/');
    n = n ? n + 1 : argv[0];
    if (*n == '-') n++;
    if (!strcmp(n, "login")) return login_main();
    if (!strcmp(n, "su")) return su_main(argc, argv);
    if (!strcmp(n, "passwd")) return passwd_main(argc, argv);
    if (!strcmp(n, "id")) return id_main(argc, argv);
    if (!strcmp(n, "whoami")) { printf("%s\n", user_name(geteuid())); return 0; }
    if (!strcmp(n, "useradd")) return useradd_main(argc, argv);
    if (!strcmp(n, "userdel")) return userdel_main(argc, argv);
    if (!strcmp(n, "groupadd")) return groupadd_main(argc, argv);
    if (!strcmp(n, "groupdel")) return groupdel_main(argc, argv);
    if (!strcmp(n, "faillock")) return faillock_main(argc, argv);
    fprintf(stderr, "accounts: run as login, su, passwd, id, whoami, useradd, userdel, groupadd, groupdel or faillock\n");
    return 1;
}
