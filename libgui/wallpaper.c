/* mgui_set_wallpaper: record the user's background image in ~/.desktop.conf. The desktop
 * re-reads that file when it changes, so the new background shows within a second. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mos/mosgui.h"

static int is_wallpaper_line(const char* l) {
    while (*l == ' ' || *l == '\t') l++;
    if (strncmp(l, "wallpaper", 9)) return 0;
    l += 9;
    while (*l == ' ' || *l == '\t') l++;
    return *l == '=';   /* "wallpaper = ..." but not "wallpaper.text = ..." */
}

int mgui_set_wallpaper(const char* path, const char* mode) {
    const char* home = getenv("HOME");
    if (!home || !*home || !path || strchr(path, '\n')) return -1;
    if (!mode || !*mode) mode = "fill";
    if (strcmp(mode, "fill") && strcmp(mode, "fit") && strcmp(mode, "stretch") && strcmp(mode, "center") &&
        strcmp(mode, "tile") && strcmp(mode, "none"))
        return -1;
    char conf[256], tmp[264];
    snprintf(conf, sizeof conf, "%s/.desktop.conf", home);
    snprintf(tmp, sizeof tmp, "%s.new", conf);
    FILE* out = fopen(tmp, "w");
    if (!out) return -1;
    FILE* in = fopen(conf, "r");
    int had = 0;
    if (in) {
        char line[512];
        while (fgets(line, sizeof line, in)) {
            if (is_wallpaper_line(line)) continue;
            fputs(line, out);
            had = 1;
        }
        fclose(in);
    }
    if (!had) fputs("# Your desktop settings; they override /etc/desktop.conf.\n", out);
    if (strcmp(mode, "none")) fprintf(out, "wallpaper = %s %s\n", path, mode);
    if (fclose(out)) return -1;
    if (rename(tmp, conf)) {
        remove(tmp);
        return -1;
    }
    return 0;
}
