/* Lock-out after failed logins (mos/faillock.h). */
#include <mos/faillock.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pwd.h>
#include <unistd.h>
#include <sys/stat.h>

void mos_faillock_config(mos_faillock_conf* c) {
    c->deny = 5;
    c->unlock_time = 60;
    c->even_deny_root = 0;
    FILE* f = fopen(MOS_FAILLOCK_CONF, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#') continue;
        char* eq = strchr(p, '=');
        if (!eq) continue;
        char* k = p;
        char* ke = eq;
        while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        *ke = 0;
        int v = atoi(eq + 1);
        if (v < 0) v = 0;
        if (!strcmp(k, "deny")) c->deny = v;
        else if (!strcmp(k, "unlock_time")) c->unlock_time = v;
        else if (!strcmp(k, "even_deny_root")) c->even_deny_root = v != 0;
    }
    fclose(f);
}

/* A user name that is safe as a file name. */
static int path_for(const char* user, char* out, size_t n) {
    if (!user || !*user || strchr(user, '/') || user[0] == '.' || strlen(user) > 32) {
        errno = EINVAL;
        return -1;
    }
    snprintf(out, n, "%s/%s", MOS_FAILLOCK_DIR, user);
    return 0;
}

int mos_faillock_get(const char* user, mos_faillock_state* s) {
    char path[96];
    s->failures = 0;
    s->last = 0;
    if (path_for(user, path, sizeof path)) return -1;
    FILE* f = fopen(path, "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    char line[64];
    long fails = 0, last = 0;
    if (fgets(line, sizeof line, f) && sscanf(line, "%ld %ld", &fails, &last) == 2 && fails > 0) {
        s->failures = (int)fails;
        s->last = (time_t)last;
    }
    fclose(f);
    return 0;
}

static int exempt(const mos_faillock_conf* c, const char* user) {
    if (c->deny == 0) return 1;
    struct passwd* pw = getpwnam(user);
    return pw && pw->pw_uid == 0 && !c->even_deny_root;
}

long mos_faillock_locked(const char* user) {
    mos_faillock_conf c;
    mos_faillock_config(&c);
    mos_faillock_state s;
    if (exempt(&c, user) || mos_faillock_get(user, &s) || s.failures < c.deny) return 0;
    if (c.unlock_time == 0) return -1;
    time_t now = time(0);
    long left = (long)(s.last + c.unlock_time - now);
    return left > 0 ? left : 0;
}

static int write_state(const char* user, int failures, time_t last) {
    char path[96];
    if (path_for(user, path, sizeof path)) return -1;
    if (failures == 0) return unlink(path) == 0 || errno == ENOENT ? 0 : -1;
    mkdir("/var", 0755);
    mkdir("/var/lib", 0755);
    if (mkdir(MOS_FAILLOCK_DIR, 0700) == 0) chmod(MOS_FAILLOCK_DIR, 0700);
    FILE* f = fopen(path, "w");
    if (!f) return -1;
    fprintf(f, "%d %ld\n", failures, (long)last);
    return fclose(f);
}

void mos_faillock_record(const char* user, int success) {
    mos_faillock_state s;
    if (mos_faillock_get(user, &s)) return;
    if (success) {
        if (s.failures) write_state(user, 0, 0);
        return;
    }
    /* a lock that has run out starts a new count */
    mos_faillock_conf c;
    mos_faillock_config(&c);
    time_t now = time(0);
    if (c.deny && c.unlock_time && s.failures >= c.deny && now - s.last >= c.unlock_time) s.failures = 0;
    write_state(user, s.failures + 1, now);
}

int mos_faillock_reset(const char* user) { return write_state(user, 0, 0); }
