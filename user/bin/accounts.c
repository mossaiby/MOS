/* Account utilities (argv[0] selects): login su passwd id whoami
 *
 *   login            console login: user name, password, then the user's shell
 *   su [-] [USER] [-c CMD]   run a shell (or CMD) as USER (default root); setuid root
 *   passwd [USER]    change a password (root may change any without the old one); setuid root
 *   id [USER]        user, group and supplementary group ids
 *   whoami           effective user name
 *
 * Passwords live in /etc/shadow (mode 0600) as PBKDF2-HMAC-SHA256 hashes (mos/crypt.h). */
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
#include <mos/mos.h>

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
    if (!getenv("PATH")) setenv("PATH", "/bin", 1);
}

static int login_main(void) {
    char user[64], password[128];
    mos_ioctl(0, MOS_TTY_SET_CTTY, 0); /* started by init: the console belongs to this session */
    for (;;) {
        if (read_line("\nMOS login: ", user, sizeof user, 1) < 0) return 1;
        if (!user[0]) continue;
        if (read_line("Password: ", password, sizeof password, 0) < 0) continue;
        struct passwd* pw = getpwnam(user);
        int ok = pw && password_ok(user, password);
        wipe(password, sizeof password);
        if (!ok) {
            mos_sleep_ms(1000); /* slow down guessing */
            printf("Login incorrect\n");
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
        int ok = password_ok(name, password);
        wipe(password, sizeof password);
        if (!ok) {
            mos_sleep_ms(1000);
            fprintf(stderr, "su: authentication failure\n");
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

/* Replace the hash of `user` in /etc/shadow (atomically via a temporary file). */
static int write_shadow(const char* user, const char* hash) {
    FILE* in = fopen("/etc/shadow", "r");
    if (!in) { perror("/etc/shadow"); return -1; }
    int fd = open("/etc/shadow.new", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    FILE* out = fd >= 0 ? fdopen(fd, "w") : 0;
    if (!out) { perror("/etc/shadow.new"); fclose(in); return -1; }
    char line[512];
    int found = 0;
    size_t ul = strlen(user);
    while (fgets(line, sizeof line, in)) {
        if (!strncmp(line, user, ul) && line[ul] == ':') {
            fprintf(out, "%s:%s:\n", user, hash);
            found = 1;
        } else {
            fputs(line, out);
        }
    }
    if (!found) fprintf(out, "%s:%s:\n", user, hash);
    fclose(in);
    if (fclose(out)) { perror("write"); return -1; }
    if (rename("/etc/shadow.new", "/etc/shadow")) { perror("rename"); return -1; }
    return 0;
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
        int ok = password_ok(user, cur);
        wipe(cur, sizeof cur);
        if (!ok) {
            mos_sleep_ms(1000);
            fprintf(stderr, "passwd: authentication failure\n");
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

int main(int argc, char** argv) {
    const char* n = strrchr(argv[0], '/');
    n = n ? n + 1 : argv[0];
    if (*n == '-') n++;
    if (!strcmp(n, "login")) return login_main();
    if (!strcmp(n, "su")) return su_main(argc, argv);
    if (!strcmp(n, "passwd")) return passwd_main(argc, argv);
    if (!strcmp(n, "id")) return id_main(argc, argv);
    if (!strcmp(n, "whoami")) { printf("%s\n", user_name(geteuid())); return 0; }
    fprintf(stderr, "accounts: run as login, su, passwd, id or whoami\n");
    return 1;
}
