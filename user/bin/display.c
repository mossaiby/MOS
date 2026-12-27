/* display: show the display driver and its modes, or change the resolution.
 *   display            driver, mode, features and the modes it can set
 *   display -l         the modes only, one per line
 *   display -s WxH     change the resolution (root); the window system follows */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <mos/mos.h>

static void usage(void) { fprintf(stderr, "usage: display [-l] [-s WIDTHxHEIGHT]\n"); }

static int parse_mode(const char* s, unsigned* w, unsigned* h) {
    char* end;
    unsigned long a = strtoul(s, &end, 10);
    if (end == s || (*end != 'x' && *end != 'X')) return -1;
    const char* p = end + 1;
    unsigned long b = strtoul(p, &end, 10);
    if (end == p || *end) return -1;
    *w = (unsigned)a;
    *h = (unsigned)b;
    return 0;
}

static int set_mode(const char* arg) {
    unsigned w, h;
    if (parse_mode(arg, &w, &h)) { usage(); return 2; }
    int r = mos_display_set_mode(w, h, 0);
    if (r < 0) {
        int e = errno;
        if (e == EOPNOTSUPP) fprintf(stderr, "display: this display cannot change its resolution\n");
        else if (e == EINVAL) fprintf(stderr, "display: %ux%u is not a mode of this display (display -l)\n", w, h);
        else fprintf(stderr, "display: %ux%u: %s\n", w, h, strerror(e));
        return 1;
    }
    if (r == 1) {   /* the window system sets it: wait for it to happen */
        mos_display_info di;
        for (int i = 0; i < 40; i++) {
            if (mos_display_get_info(&di) == 0 && di.width == w && di.height == h) break;
            usleep(50000);
        }
        if (di.width != w || di.height != h) {
            fprintf(stderr, "display: the window system did not change to %ux%u\n", w, h);
            return 1;
        }
    }
    printf("display: %ux%u\n", w, h);
    return 0;
}

int main(int argc, char** argv) {
    int list = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-l")) list = 1;
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) return set_mode(argv[++i]);
        else { usage(); return 2; }
    }
    mos_display_info di;
    if (mos_display_get_info(&di) < 0) {
        perror("display");
        return 1;
    }
    if (list) {
        for (unsigned i = 0; i < di.nmodes; i++) printf("%ux%u\n", di.modes[i].width, di.modes[i].height);
        return 0;
    }
    printf("driver:    %s\n", di.driver);
    printf("mode:      %ux%u, 32 bpp, pitch %u\n", di.width, di.height, di.pitch);
    printf("features: %s%s%s%s\n", di.flags & MOS_DISPLAY_MODESET ? " mode setting" : "",
           di.flags & MOS_DISPLAY_HW_CURSOR ? " hardware-cursor" : "", di.flags & MOS_DISPLAY_FLUSH ? " flushed" : "",
           di.flags ? "" : " none (fixed firmware framebuffer)");
    if (di.preferred_w) printf("preferred: %ux%u\n", di.preferred_w, di.preferred_h);
    if (di.nscreens > 1) {
        printf("screens:   %u,", di.nscreens);
        for (unsigned i = 0; i < di.nscreens && i < MOS_MAX_SCREENS; i++)
            printf(" %ux%u+%d+%d", di.screens[i].w, di.screens[i].h, di.screens[i].x, di.screens[i].y);
        printf("\n");
    }
    printf("modes:    ");
    for (unsigned i = 0; i < di.nmodes; i++) printf(" %ux%u", di.modes[i].width, di.modes[i].height);
    printf("\n");
    return 0;
}
