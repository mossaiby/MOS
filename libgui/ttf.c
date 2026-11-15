/* TrueType rendering for libmosgui: a small parser for the tables needed to draw text
 * (head, hhea, maxp, hmtx, loca, glyf, cmap formats 4 and 12) and an anti-aliasing
 * rasteriser (signed-area coverage accumulation, the technique used by font-rs).
 * Quadratic outlines are flattened into line segments. No kerning. The only hinting is
 * vertical: the scale is adjusted so the x-height lands on a whole pixel, which keeps the
 * tops of lower-case letters sharp at UI sizes. Coverage is lightly boosted so thin stems
 * at small sizes do not wash out.
 * Written for MOS from the OpenType specification. */
#include <mos/mosgui.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

typedef struct {
    uint8_t* data;
    size_t size;
    uint32_t glyf, loca, hmtx, cmap_sub;
    int cmap_format;
    int loca_long;
    int units_per_em;
    int ascender, descender, line_gap;
    int num_hmetrics, num_glyphs;
    char path[96];
} ttf_file;

typedef struct glyph {
    uint32_t cp;
    int w, h, left, top;     /* bitmap size; offset from pen position / baseline */
    float advance;           /* pixels */
    uint8_t* alpha;
    struct glyph* next;
} glyph;

struct mgui_font {
    ttf_file* file;
    float scale;             /* pixels per font unit, horizontally */
    float scale_y;           /* vertically (x-height snapped to the pixel grid) */
    int px;
    int ascent, descent, height;
    glyph* ascii[128];
    glyph* other[64];        /* hash buckets for other code points */
};

static inline uint16_t u16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline int16_t s16(const uint8_t* p) { return (int16_t)u16(p); }
static inline uint32_t u32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static uint32_t find_table(const ttf_file* f, const char* tag) {
    if (f->size < 12) return 0;
    int n = u16(f->data + 4);
    for (int i = 0; i < n; i++) {
        const uint8_t* r = f->data + 12 + 16 * i;
        if ((size_t)(12 + 16 * i + 16) > f->size) return 0;
        if (!memcmp(r, tag, 4)) {
            uint32_t off = u32(r + 8), len = u32(r + 12);
            return (size_t)off + len <= f->size ? off : 0;
        }
    }
    return 0;
}

static int parse(ttf_file* f) {
    uint32_t head = find_table(f, "head"), hhea = find_table(f, "hhea"), maxp = find_table(f, "maxp");
    f->glyf = find_table(f, "glyf");
    f->loca = find_table(f, "loca");
    f->hmtx = find_table(f, "hmtx");
    uint32_t cmap = find_table(f, "cmap");
    if (!head || !hhea || !maxp || !f->glyf || !f->loca || !f->hmtx || !cmap) return -1;
    f->units_per_em = u16(f->data + head + 18);
    f->loca_long = s16(f->data + head + 50) != 0;
    f->ascender = s16(f->data + hhea + 4);
    f->descender = s16(f->data + hhea + 6);
    f->line_gap = s16(f->data + hhea + 8);
    f->num_hmetrics = u16(f->data + hhea + 34);
    f->num_glyphs = u16(f->data + maxp + 4);
    /* prefer a full-Unicode subtable (format 12), then BMP (format 4) */
    int n = u16(f->data + cmap + 2);
    for (int pass = 0; pass < 2 && !f->cmap_sub; pass++) {
        for (int i = 0; i < n; i++) {
            const uint8_t* r = f->data + cmap + 4 + 8 * i;
            int plat = u16(r), enc = u16(r + 2);
            uint32_t sub = cmap + u32(r + 4);
            if (sub + 4 > f->size) continue;
            int fmt = u16(f->data + sub);
            int unicode = plat == 0 || (plat == 3 && (enc == 1 || enc == 10));
            if (unicode && ((pass == 0 && fmt == 12) || (pass == 1 && fmt == 4))) {
                f->cmap_sub = sub;
                f->cmap_format = fmt;
                break;
            }
        }
    }
    return f->cmap_sub && f->units_per_em ? 0 : -1;
}

static int glyph_index(const ttf_file* f, uint32_t cp) {
    const uint8_t* t = f->data + f->cmap_sub;
    if (f->cmap_format == 4) {
        if (cp > 0xFFFF) return 0;
        int segs = u16(t + 6) / 2;
        const uint8_t* ends = t + 14;
        const uint8_t* starts = ends + 2 * segs + 2;
        const uint8_t* deltas = starts + 2 * segs;
        const uint8_t* ranges = deltas + 2 * segs;
        for (int i = 0; i < segs; i++) {
            if (cp > u16(ends + 2 * i)) continue;
            uint16_t start = u16(starts + 2 * i);
            if (cp < start) return 0;
            uint16_t ro = u16(ranges + 2 * i);
            if (!ro) return (uint16_t)(cp + s16(deltas + 2 * i));
            const uint8_t* g = ranges + 2 * i + ro + 2 * (cp - start);
            uint16_t gi = u16(g);
            return gi ? (uint16_t)(gi + s16(deltas + 2 * i)) : 0;
        }
        return 0;
    }
    uint32_t groups = u32(t + 12);
    for (uint32_t i = 0; i < groups; i++) {
        const uint8_t* g = t + 16 + 12 * i;
        uint32_t s = u32(g), e = u32(g + 4);
        if (cp >= s && cp <= e) return (int)(u32(g + 8) + (cp - s));
    }
    return 0;
}

static uint32_t glyph_offset(const ttf_file* f, int gi, uint32_t* len) {
    if (gi < 0 || gi >= f->num_glyphs) { *len = 0; return 0; }
    uint32_t a, b;
    if (f->loca_long) {
        a = u32(f->data + f->loca + 4 * gi);
        b = u32(f->data + f->loca + 4 * gi + 4);
    } else {
        a = 2u * u16(f->data + f->loca + 2 * gi);
        b = 2u * u16(f->data + f->loca + 2 * gi + 2);
    }
    *len = b > a ? b - a : 0;
    return f->glyf + a;
}

static int advance_units(const ttf_file* f, int gi) {
    int i = gi < f->num_hmetrics ? gi : f->num_hmetrics - 1;
    return u16(f->data + f->hmtx + 4 * i);
}

/* ---------------------------------------------------------------- outlines */
typedef struct {
    float* acc;
    int w, h;
    float scale, scale_y, ox, oy;   /* pixel = (unit * scale - ox, oy - unit * scale_y) */
} raster;

static void line(raster* r, float x0, float y0, float x1, float y1) {
    if (y0 == y1) return;
    float dir = 1;
    if (y0 > y1) {
        float t;
        dir = -1;
        t = x0; x0 = x1; x1 = t;
        t = y0; y0 = y1; y1 = t;
    }
    float dxdy = (x1 - x0) / (y1 - y0);
    float x = x0;
    if (y0 < 0) { x -= y0 * dxdy; y0 = 0; }
    if (y1 > r->h) y1 = (float)r->h;
    for (int y = (int)y0; y < r->h && y < y1; y++) {
        float* row = r->acc + y * (r->w + 2);
        float dy = ((y + 1 < y1) ? y + 1 : y1) - (y > y0 ? y : y0);
        float xn = x + dxdy * dy;
        float d = dy * dir;
        float a = x < xn ? x : xn, b = x < xn ? xn : x;
        if (a < 0) a = 0;
        if (b < 0) b = 0;
        if (a > r->w) a = (float)r->w;
        if (b > r->w) b = (float)r->w;
        int a0 = (int)floorf(a);
        int b1 = (int)ceilf(b);
        if (b1 <= a0 + 1) {
            float xm = 0.5f * (x + xn) - a0;
            if (xm < 0) xm = 0;
            if (xm > 1) xm = 1;
            row[a0] += d - d * xm;
            row[a0 + 1] += d * xm;
        } else {
            float s = 1.0f / (b - a);
            float f0 = a - a0;
            float c0 = 0.5f * s * (1 - f0) * (1 - f0);
            float f1 = b - b1 + 1;
            float cm = 0.5f * s * f1 * f1;
            row[a0] += d * c0;
            if (b1 == a0 + 2) {
                row[a0 + 1] += d * (1 - c0 - cm);
            } else {
                float c1 = s * (1.5f - f0);
                row[a0 + 1] += d * (c1 - c0);
                for (int xi = a0 + 2; xi < b1 - 1; xi++) row[xi] += d * s;
                float c2 = c1 + (b1 - a0 - 3) * s;
                row[b1 - 1] += d * (1 - c2 - cm);
            }
            row[b1] += d * cm;
        }
        x = xn;
    }
}

static void to_px(const raster* r, float ux, float uy, float* px, float* py) {
    *px = ux * r->scale - r->ox;
    *py = r->oy - uy * r->scale_y;
}

static void quad(raster* r, float x0, float y0, float cx, float cy, float x1, float y1) {
    float dd = fabsf(x0 - 2 * cx + x1) + fabsf(y0 - 2 * cy + y1);
    int n = 1 + (int)sqrtf(dd * 4);
    if (n > 16) n = 16;
    float px = x0, py = y0;
    for (int i = 1; i <= n; i++) {
        float t = (float)i / n, u = 1 - t;
        float qx = u * u * x0 + 2 * u * t * cx + t * t * x1;
        float qy = u * u * y0 + 2 * u * t * cy + t * t * y1;
        line(r, px, py, qx, qy);
        px = qx;
        py = qy;
    }
}

/* Draw glyph gi (with a 2x3 transform in font units: x' = a x + c y + e, y' = b x + d y + f). */
static void outline(raster* r, const ttf_file* f, int gi, const float m[6], int depth) {
    uint32_t len, off = glyph_offset(f, gi, &len);
    if (!len || depth > 4 || off + 10 > f->size) return;
    const uint8_t* g = f->data + off;
    int nc = s16(g);
    if (nc < 0) { /* composite */
        const uint8_t* p = g + 10;
        for (;;) {
            uint16_t flags = u16(p), sub = u16(p + 2);
            p += 4;
            float dx, dy;
            if (flags & 1) { dx = s16(p); dy = s16(p + 2); p += 4; }
            else { dx = (int8_t)p[0]; dy = (int8_t)p[1]; p += 2; }
            float a = 1, b = 0, c = 0, d = 1;
            if (flags & 0x8) { a = d = s16(p) / 16384.0f; p += 2; }
            else if (flags & 0x40) { a = s16(p) / 16384.0f; d = s16(p + 2) / 16384.0f; p += 4; }
            else if (flags & 0x80) {
                a = s16(p) / 16384.0f; b = s16(p + 2) / 16384.0f; c = s16(p + 4) / 16384.0f; d = s16(p + 6) / 16384.0f;
                p += 8;
            }
            if (!(flags & 2)) dx = dy = 0; /* point matching is not supported */
            float mm[6] = {m[0] * a + m[2] * b, m[1] * a + m[3] * b, m[0] * c + m[2] * d, m[1] * c + m[3] * d,
                           m[0] * dx + m[2] * dy + m[4], m[1] * dx + m[3] * dy + m[5]};
            outline(r, f, sub, mm, depth + 1);
            if (!(flags & 0x20)) break;
        }
        return;
    }
    const uint8_t* ends = g + 10;
    int npts = nc ? u16(ends + 2 * (nc - 1)) + 1 : 0;
    if (npts <= 0 || npts > 4096) return;
    const uint8_t* p = ends + 2 * nc;
    p += 2 + u16(p); /* instructions */
    uint8_t* fl = (uint8_t*)malloc((size_t)npts);
    float* xs = (float*)malloc(sizeof(float) * (size_t)npts * 2);
    if (!fl || !xs) { free(fl); free(xs); return; }
    float* ys = xs + npts;
    for (int i = 0; i < npts;) {
        uint8_t v = *p++;
        int rep = (v & 8) ? *p++ : 0;
        for (int k = 0; k <= rep && i < npts; k++) fl[i++] = v;
    }
    int v = 0;
    for (int i = 0; i < npts; i++) {
        if (fl[i] & 2) { v += (fl[i] & 16) ? *p : -*p; p++; }
        else if (!(fl[i] & 16)) { v += s16(p); p += 2; }
        xs[i] = (float)v;
    }
    v = 0;
    for (int i = 0; i < npts; i++) {
        if (fl[i] & 4) { v += (fl[i] & 32) ? *p : -*p; p++; }
        else if (!(fl[i] & 32)) { v += s16(p); p += 2; }
        ys[i] = (float)v;
    }
    for (int i = 0; i < npts; i++) { /* transform, then to pixels */
        float x = xs[i], y = ys[i];
        to_px(r, m[0] * x + m[2] * y + m[4], m[1] * x + m[3] * y + m[5], &xs[i], &ys[i]);
    }
    int start = 0;
    for (int c = 0; c < nc; c++) {
        int end = u16(ends + 2 * c);
        int n = end - start + 1;
        if (n >= 2) {
            /* starting on-curve point (or the midpoint of two off-curve points) */
            int first = start;
            float sx, sy;
            if (fl[start] & 1) { sx = xs[start]; sy = ys[start]; first = start + 1; }
            else if (fl[end] & 1) { sx = xs[end]; sy = ys[end]; }
            else { sx = 0.5f * (xs[start] + xs[end]); sy = 0.5f * (ys[start] + ys[end]); }
            float cx = sx, cy = sy;
            int have_ctrl = 0;
            float qx = 0, qy = 0;
            for (int k = 0; k < n; k++) {
                int i = start + (first - start + k) % n;
                float px = xs[i], py = ys[i];
                if (fl[i] & 1) {
                    if (have_ctrl) quad(r, cx, cy, qx, qy, px, py);
                    else line(r, cx, cy, px, py);
                    cx = px; cy = py;
                    have_ctrl = 0;
                } else {
                    if (have_ctrl) {
                        float mx = 0.5f * (qx + px), my = 0.5f * (qy + py);
                        quad(r, cx, cy, qx, qy, mx, my);
                        cx = mx; cy = my;
                    }
                    qx = px; qy = py;
                    have_ctrl = 1;
                }
            }
            if (have_ctrl) quad(r, cx, cy, qx, qy, sx, sy);
            else line(r, cx, cy, sx, sy);
        }
        start = end + 1;
    }
    free(fl);
    free(xs);
}

/* Coverage curve: partly covered pixels get a little more ink (a^0.8). */
#define CONTRAST 0.8f

/* Set by tools/mkfont, whose thresholded 8x16 console font is tuned for plain rendering. */
int mgui_ttf_plain;

static glyph* render(mgui_font* font, uint32_t cp) {
    ttf_file* f = font->file;
    int gi = glyph_index(f, cp);
    glyph* gl = (glyph*)calloc(1, sizeof *gl);
    if (!gl) return 0;
    gl->cp = cp;
    gl->advance = advance_units(f, gi) * font->scale;
    uint32_t len, off = glyph_offset(f, gi, &len);
    if (len >= 10) {
        const uint8_t* g = f->data + off;
        int x0 = (int)floorf(s16(g + 2) * font->scale) - 1, y0 = (int)floorf(s16(g + 4) * font->scale_y) - 1;
        int x1 = (int)ceilf(s16(g + 6) * font->scale) + 1, y1 = (int)ceilf(s16(g + 8) * font->scale_y) + 1;
        int w = x1 - x0, h = y1 - y0;
        if (w > 0 && h > 0 && w < 512 && h < 512) {
            raster r = {(float*)calloc((size_t)(w + 2) * h + 1, sizeof(float)), w, h, font->scale, font->scale_y, (float)x0, (float)y1};
            gl->alpha = (uint8_t*)malloc((size_t)w * h);
            if (r.acc && gl->alpha) {
                float m[6] = {1, 0, 0, 1, 0, 0};
                outline(&r, f, gi, m, 0);
                for (int y = 0; y < h; y++) {
                    float acc = 0;
                    const float* row = r.acc + y * (w + 2);
                    for (int x = 0; x < w; x++) {
                        acc += row[x];
                        float a = fabsf(acc);
                        if (a > 0 && a < 1 && !mgui_ttf_plain) a = powf(a, CONTRAST);
                        gl->alpha[y * w + x] = (uint8_t)(a >= 1 ? 255 : a * 255 + 0.5f);
                    }
                }
                gl->w = w;
                gl->h = h;
                gl->left = x0;
                gl->top = y1;
            }
            free(r.acc);
        }
    }
    return gl;
}

static glyph* get_glyph(mgui_font* f, uint32_t cp) {
    glyph** slot = cp < 128 ? &f->ascii[cp] : &f->other[cp % 64];
    for (glyph* g = *slot; g; g = g->next)
        if (g->cp == cp) return g;
    glyph* g = render(f, cp);
    if (!g) return 0;
    g->next = *slot;
    *slot = g;
    return g;
}

/* ---------------------------------------------------------------- public API */
static ttf_file* g_files[8];

static ttf_file* load_file(const char* path) {
    for (int i = 0; i < 8; i++)
        if (g_files[i] && !strcmp(g_files[i]->path, path)) return g_files[i];
    FILE* fp = fopen(path, "rb");
    if (!fp) return 0;
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    ttf_file* f = (ttf_file*)calloc(1, sizeof *f);
    if (f && size > 12) f->data = (uint8_t*)malloc((size_t)size);
    if (!f || !f->data || fread(f->data, 1, (size_t)size, fp) != (size_t)size) {
        fclose(fp);
        if (f) free(f->data);
        free(f);
        return 0;
    }
    fclose(fp);
    f->size = (size_t)size;
    strncpy(f->path, path, sizeof f->path - 1);
    if (parse(f)) {
        free(f->data);
        free(f);
        return 0;
    }
    for (int i = 0; i < 8; i++)
        if (!g_files[i]) { g_files[i] = f; break; }
    return f;
}

mgui_font* mgui_font_open(const char* path, int px) {
    ttf_file* file = load_file(path);
    if (!file || px < 4 || px > 256) return 0;
    mgui_font* f = (mgui_font*)calloc(1, sizeof *f);
    if (!f) return 0;
    f->file = file;
    f->px = px;
    f->scale = f->scale_y = (float)px / file->units_per_em;
    /* x-height from the 'x' glyph's bounding box; round it to whole pixels (by at most 8%) */
    uint32_t len, off = glyph_offset(file, glyph_index(file, 'x'), &len);
    if (len >= 10 && px <= 48 && !mgui_ttf_plain) {
        float xh = s16(file->data + off + 8) * f->scale;
        if (xh >= 3) {
            float k = roundf(xh) / xh;
            if (k >= 0.92f && k <= 1.08f) f->scale_y = f->scale * k;
        }
    }
    f->ascent = (int)ceilf(file->ascender * f->scale_y);
    f->descent = (int)ceilf(-file->descender * f->scale_y);
    f->height = f->ascent + f->descent + (int)ceilf(file->line_gap * f->scale_y);
    return f;
}

mgui_font* mgui_font_ui(void) {
    static mgui_font* f;
    static int tried;
    if (!tried) { tried = 1; f = mgui_font_open(MGUI_FONT_SANS, MGUI_UI_PX); }
    return f;
}

mgui_font* mgui_font_ui_bold(void) {
    static mgui_font* f;
    static int tried;
    if (!tried) { tried = 1; f = mgui_font_open(MGUI_FONT_SANS_BOLD, MGUI_UI_PX); if (!f) f = mgui_font_ui(); }
    return f;
}

int mgui_font_height(const mgui_font* f) { return f ? f->height : MGUI_FONT_H; }
int mgui_font_ascent(const mgui_font* f) { return f ? f->ascent : 12; }

/* Decode one UTF-8 sequence (invalid bytes map to U+FFFD). */
static uint32_t utf8_next(const char** s) {
    const unsigned char* p = (const unsigned char*)*s;
    uint32_t c = *p++;
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (c >= 0x80 && !extra) { *s = (const char*)p; return 0xFFFD; }
    if (extra) c &= 0x3F >> extra;
    for (int i = 0; i < extra; i++) {
        if ((*p & 0xC0) != 0x80) { *s = (const char*)p; return 0xFFFD; }
        c = c << 6 | (*p++ & 0x3F);
    }
    *s = (const char*)p;
    return c;
}

int mgui_text_width(mgui_font* f, const char* s) {
    if (!f) return (int)strlen(s) * MGUI_FONT_W;
    float x = 0;
    while (*s) {
        glyph* g = get_glyph(f, utf8_next(&s));
        if (g) x += g->advance;
    }
    return (int)ceilf(x);
}

static inline uint32_t blend(uint32_t dst, uint32_t src, unsigned a) {
    unsigned ia = 255 - a;
    unsigned r = (((src >> 16) & 255) * a + ((dst >> 16) & 255) * ia + 127) / 255;
    unsigned g = (((src >> 8) & 255) * a + ((dst >> 8) & 255) * ia + 127) / 255;
    unsigned b = ((src & 255) * a + (dst & 255) * ia + 127) / 255;
    return r << 16 | g << 8 | b;
}

int mgui_draw_text(mgui_canvas* c, mgui_font* f, int x, int y, const char* s, uint32_t color) {
    return mgui_draw_text_alpha(c, f, x, y, s, color, 255);
}

int mgui_draw_text_alpha(mgui_canvas* c, mgui_font* f, int x, int y, const char* s, uint32_t color, unsigned opacity) {
    if (!f) return mgui_text(c, x, y, s, color); /* no TrueType font: bitmap fallback */
    if (opacity > 255) opacity = 255;
    float pen = (float)x;
    int baseline = y + f->ascent;
    while (*s) {
        glyph* g = get_glyph(f, utf8_next(&s));
        if (!g) continue;
        int gx = (int)floorf(pen + 0.5f) + g->left, gy = baseline - g->top;
        for (int row = 0; row < g->h; row++) {
            int py = gy + row;
            if (py < c->cy0 || py >= c->cy1) continue;
            uint32_t* dst = c->px + py * c->stride;
            const uint8_t* a = g->alpha + row * g->w;
            for (int col = 0; col < g->w; col++) {
                int px = gx + col;
                if (!a[col] || px < c->cx0 || px >= c->cx1) continue;
                unsigned al = opacity == 255 ? a[col] : (a[col] * opacity + 127) / 255;
                dst[px] = al == 255 ? color : blend(dst[px], color, al);
            }
        }
        pen += g->advance;
    }
    return (int)ceilf(pen) - x;
}
