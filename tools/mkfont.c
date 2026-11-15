/* mkfont: render an 8x16 bitmap console font (256 glyphs x 16 bytes, MSB = left pixel)
 * from a monospaced TrueType font with libmosgui's rasteriser (libgui/ttf.c).
 * Used for UEFI boots, which have no VGA BIOS font to copy.
 *   mkfont FONT.ttf OUT.bin
 * Code points 32..126 come from the font; 128..255 follow code page 437 where the font
 * has the glyph (box drawing, shades, Latin letters); the rest stay blank. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mos/mosgui.h>

int mgui_text(mgui_canvas* c, int x, int y, const char* s, uint32_t color) {
    (void)c; (void)x; (void)y; (void)color;
    return (int)strlen(s) * 8;
}

/* Unicode for CP437 128..255 */
static const unsigned short cp437[128] = {
    0xC7, 0xFC, 0xE9, 0xE2, 0xE4, 0xE0, 0xE5, 0xE7, 0xEA, 0xEB, 0xE8, 0xEF, 0xEE, 0xEC, 0xC4, 0xC5,
    0xC9, 0xE6, 0xC6, 0xF4, 0xF6, 0xF2, 0xFB, 0xF9, 0xFF, 0xD6, 0xDC, 0xA2, 0xA3, 0xA5, 0x20A7, 0x192,
    0xE1, 0xED, 0xF3, 0xFA, 0xF1, 0xD1, 0xAA, 0xBA, 0xBF, 0x2310, 0xAC, 0xBD, 0xBC, 0xA1, 0xAB, 0xBB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x3B1, 0xDF, 0x393, 0x3C0, 0x3A3, 0x3C3, 0xB5, 0x3C4, 0x3A6, 0x398, 0x3A9, 0x3B4, 0x221E, 0x3C6, 0x3B5, 0x2229,
    0x2261, 0xB1, 0x2265, 0x2264, 0x2320, 0x2321, 0xF7, 0x2248, 0xB0, 0x2219, 0xB7, 0x221A, 0x207F, 0xB2, 0x25A0, 0xA0};

static int utf8(unsigned cp, char* out) {
    if (cp < 0x80) { out[0] = (char)cp; out[1] = 0; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | cp >> 6); out[1] = (char)(0x80 | (cp & 63)); out[2] = 0; return 2; }
    out[0] = (char)(0xE0 | cp >> 12); out[1] = (char)(0x80 | ((cp >> 6) & 63)); out[2] = (char)(0x80 | (cp & 63));
    out[3] = 0;
    return 3;
}

extern int mgui_ttf_plain; /* libgui/ttf.c: no x-height snapping or contrast curve */

int main(int argc, char** argv) {
    mgui_ttf_plain = 1;
    if (argc < 3) { fprintf(stderr, "usage: mkfont FONT.ttf OUT.bin\n"); return 2; }
    mgui_font* f = mgui_font_open(argv[1], 13);   /* 13 px: about 8 px advance, 16 px line */
    if (!f) { fprintf(stderr, "mkfont: cannot load %s\n", argv[1]); return 1; }
    static unsigned char out[4096];
    uint32_t cell[16 * 16];
    int top = (16 - mgui_font_height(f)) / 2;
    for (int c = 32; c < 256; c++) {
        if (c == 127) continue;
        unsigned cp = c < 128 ? (unsigned)c : cp437[c - 128];
        if (cp == 0xA0) continue;
        char s[8];
        utf8(cp, s);
        for (int i = 0; i < 16 * 16; i++) cell[i] = 0xFFFFFF;
        mgui_canvas cv = {cell, 16, 16, 16, 0, 0, 16, 16};
        mgui_draw_text(&cv, f, 0, top, s, 0x000000);
        for (int y = 0; y < 16; y++) {
            unsigned char bits = 0;
            for (int x = 0; x < 8; x++)
                if ((cell[y * 16 + x] & 0xFF) < 110) bits |= (unsigned char)(0x80 >> x); /* dark enough */
            out[c * 16 + y] = bits;
        }
    }
    FILE* o = fopen(argv[2], "wb");
    if (!o || fwrite(out, 1, sizeof out, o) != sizeof out) { perror(argv[2]); return 1; }
    fclose(o);
    return 0;
}
