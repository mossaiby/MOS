/* clip: the desktop clipboard from the command line.
 *   clip        copy standard input to the clipboard (as text)
 *   clip -o     write the clipboard to standard output
 *   clip -c     empty the clipboard */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mos/mosgui.h>
#include <mos/compositor.h>

static int usage(void) {
    fprintf(stderr, "usage: clip [-o | -c]\n");
    return 2;
}

int main(int argc, char** argv) {
    if (argc > 2) return usage();
    if (argc == 2 && !strcmp(argv[1], "-o")) {
        size_t n;
        int kind;
        char* t = mgui_clipboard_get(&n, &kind);
        if (!t) { fprintf(stderr, "clip: the clipboard is not available\n"); return 1; }
        fwrite(t, 1, n, stdout);
        free(t);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "-c")) {
        if (mgui_clipboard_set("", 0, MOS_CLIP_TEXT) < 0) { fprintf(stderr, "clip: the clipboard is not available\n"); return 1; }
        return 0;
    }
    if (argc == 2) return usage();
    size_t cap = 4096, n = 0;
    char* buf = malloc(cap);
    for (;;) {
        if (!buf) { fprintf(stderr, "clip: out of memory\n"); return 1; }
        ssize_t r = read(0, buf + n, cap - n);
        if (r < 0) { perror("clip"); return 1; }
        if (r == 0) break;
        n += (size_t)r;
        if (n > MOS_CLIP_MAX) { fprintf(stderr, "clip: more than %u bytes\n", MOS_CLIP_MAX); return 1; }
        if (n == cap) buf = realloc(buf, cap *= 2);
    }
    if (mgui_clipboard_set(buf, n, MOS_CLIP_TEXT) < 0) { fprintf(stderr, "clip: the clipboard is not available\n"); return 1; }
    free(buf);
    return 0;
}
