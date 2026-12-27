/* init: first user process. Reads /etc/init.conf and starts the listed programs.
 * Lines:  "respawn PROGRAM ARGS..."  (restarted when it exits)
 *         "once PROGRAM ARGS..."     (started once, detached)
 * Without a config file it runs /bin/sh on the console and restarts it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mos/mos.h>

#define MAX_ENTRIES 8

typedef struct {
    char* argv[16];
    int respawn;
    pid_t pid;
} entry;

static entry g_entries[MAX_ENTRIES];
static int g_n;

static void parse(char* line) {
    if (g_n >= MAX_ENTRIES) return;
    char* save;
    char* kind = strtok_r(line, " \t\n", &save);
    if (!kind || kind[0] == '#') return;
    entry* e = &g_entries[g_n];
    e->respawn = !strcmp(kind, "respawn");
    if (!e->respawn && strcmp(kind, "once")) return;
    int argc = 0;
    char* a;
    while (argc < 15 && (a = strtok_r(0, " \t\n", &save))) e->argv[argc++] = strdup(a);
    e->argv[argc] = 0;
    if (argc) g_n++;
}

static void start(entry* e) {
    e->pid = mos_spawn(e->argv[0], e->argv, environ, 0, (e->respawn ? 0 : MOS_SPAWN_DETACH) | MOS_SPAWN_SETSID);
    if (e->pid < 0) fprintf(stderr, "init: cannot start %s\n", e->argv[0]);
}

int main(void) {
    setenv("PATH", "/bin:/usr/bin", 0);
    setenv("HOME", "/home", 0);
    chdir("/home");
    FILE* m = fopen("/etc/motd", "r");
    if (m) {
        char line[256];
        while (fgets(line, sizeof line, m)) fputs(line, stdout);
        fclose(m);
    }
    FILE* f = fopen("/etc/init.conf", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) parse(line);
        fclose(f);
    }
    if (g_n == 0) {
        char l[] = "respawn /bin/sh";
        parse(l);
    }
    for (int i = 0; i < g_n; i++) start(&g_entries[i]);
    for (;;) {
        int st;
        pid_t pid = wait(&st);
        if (pid < 0) {
            int any = 0;
            for (int i = 0; i < g_n; i++) any |= g_entries[i].respawn;
            if (!any) return 0;
            mos_sleep_ms(500);
            for (int i = 0; i < g_n; i++)
                if (g_entries[i].respawn && g_entries[i].pid < 0) start(&g_entries[i]);
            continue;
        }
        for (int i = 0; i < g_n; i++) {
            if (g_entries[i].pid == pid && g_entries[i].respawn) {
                mos_sleep_ms(200);
                start(&g_entries[i]);
            }
        }
    }
}
