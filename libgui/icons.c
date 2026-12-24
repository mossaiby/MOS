/* libmosgui icons: a small set of vector icons drawn at any size with anti-aliased edges.
 * Each icon is a list of shapes in a 0..1 box, each shape given by a signed distance
 * function (negative inside); a pixel's coverage is 0.5 - distance (in pixels), clamped. */
#include <mos/mosgui.h>
#include <math.h>
#include <string.h>
#include <ctype.h>

typedef struct { float x, y; } vec;

enum { S_RRECT, S_CIRCLE, S_CAPSULE, S_RING, S_POLY };

typedef struct {
    int kind;
    float a, b, c, d, r;     /* rrect: x0 y0 x1 y1 radius; circle: cx cy - - r; capsule: x0 y0 x1 y1 r;
                                ring: cx cy - - r, width in c */
    const vec* pts;          /* convex polygon, clockwise on screen */
    int npts;
} shape;

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float mnf(float a, float b) { return a < b ? a : b; }
static float mxf(float a, float b) { return a > b ? a : b; }

/* distance in icon units */
static float sdist(const shape* s, float px, float py) {
    switch (s->kind) {
    case S_RRECT: {
        float cx = (s->a + s->c) / 2, cy = (s->b + s->d) / 2;
        float qx = fabsf(px - cx) - ((s->c - s->a) / 2 - s->r), qy = fabsf(py - cy) - ((s->d - s->b) / 2 - s->r);
        float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
        float in = qx > qy ? qx : qy;
        return sqrtf(ox * ox + oy * oy) + (in < 0 ? in : 0) - s->r;
    }
    case S_CIRCLE: return sqrtf((px - s->a) * (px - s->a) + (py - s->b) * (py - s->b)) - s->r;
    case S_RING: return fabsf(sqrtf((px - s->a) * (px - s->a) + (py - s->b) * (py - s->b)) - s->r) - s->c;
    case S_CAPSULE: {
        float bx = s->c - s->a, by = s->d - s->b, ax = px - s->a, ay = py - s->b;
        float l = bx * bx + by * by;
        float t = l > 0 ? clampf((ax * bx + ay * by) / l, 0, 1) : 0;
        float dx = ax - bx * t, dy = ay - by * t;
        return sqrtf(dx * dx + dy * dy) - s->r;
    }
    case S_POLY: {
        float d = -1e9f;
        for (int i = 0; i < s->npts; i++) {
            vec p0 = s->pts[i], p1 = s->pts[(i + 1) % s->npts];
            float ex = p1.x - p0.x, ey = p1.y - p0.y, l = sqrtf(ex * ex + ey * ey);
            if (l <= 0) continue;
            float e = ((px - p0.x) * ey - (py - p0.y) * ex) / l;   /* outward normal for clockwise order */
            if (e > d) d = e;
        }
        return d;
    }
    }
    return 1;
}

static uint32_t blend(uint32_t dst, uint32_t src, unsigned a) {
    unsigned rb = ((src & 0xFF00FF) * a + (dst & 0xFF00FF) * (255 - a)) >> 8 & 0xFF00FF;
    unsigned g = ((src & 0x00FF00) * a + (dst & 0x00FF00) * (255 - a)) >> 8 & 0x00FF00;
    return rb | g;
}

static uint32_t mix(uint32_t a, uint32_t b, float t) {
    unsigned k = (unsigned)(clampf(t, 0, 1) * 255);
    return blend(a, b, k);
}

/* Fill a shape with a vertical gradient top..bottom (over the shape's box in the icon) */
static void fill(mgui_canvas* c, int ox, int oy, int size, const shape* s, uint32_t top, uint32_t bottom, unsigned opacity) {
    float x0, y0, x1, y1, pad = 2.0f / size;
    switch (s->kind) {
    case S_RRECT: case S_CAPSULE:
        x0 = mnf(s->a, s->c) - s->r; x1 = mxf(s->a, s->c) + s->r;
        y0 = mnf(s->b, s->d) - s->r; y1 = mxf(s->b, s->d) + s->r;
        if (s->kind == S_RRECT) { x0 = s->a; y0 = s->b; x1 = s->c; y1 = s->d; }
        break;
    case S_POLY:
        x0 = y0 = 1e9f; x1 = y1 = -1e9f;
        for (int i = 0; i < s->npts; i++) {
            x0 = mnf(x0, s->pts[i].x); x1 = mxf(x1, s->pts[i].x);
            y0 = mnf(y0, s->pts[i].y); y1 = mxf(y1, s->pts[i].y);
        }
        break;
    default: {
        float r = s->r + (s->kind == S_RING ? s->c : 0);
        x0 = s->a - r; x1 = s->a + r; y0 = s->b - r; y1 = s->b + r;
    }
    }
    int px0 = ox + (int)floorf((x0 - pad) * size), px1 = ox + (int)ceilf((x1 + pad) * size);
    int py0 = oy + (int)floorf((y0 - pad) * size), py1 = oy + (int)ceilf((y1 + pad) * size);
    if (px0 < c->cx0) px0 = c->cx0;
    if (py0 < c->cy0) py0 = c->cy0;
    if (px1 > c->cx1) px1 = c->cx1;
    if (py1 > c->cy1) py1 = c->cy1;
    float h = y1 - y0 > 0 ? y1 - y0 : 1;
    for (int py = py0; py < py1; py++) {
        float v = (py - oy + 0.5f) / size;
        uint32_t col = top == bottom ? top : mix(top, bottom, (v - y0) / h);
        uint32_t* row = c->px + (size_t)py * c->stride;
        for (int px = px0; px < px1; px++) {
            float u = (px - ox + 0.5f) / size;
            float cov = clampf(0.5f - sdist(s, u, v) * size, 0, 1);
            if (cov <= 0) continue;
            unsigned a = (unsigned)(cov * opacity);
            row[px] = a >= 255 ? col : blend(row[px], col, a);
        }
    }
}

#define RR(x0, y0, x1, y1, r) (&(shape){S_RRECT, x0, y0, x1, y1, r, 0, 0})
#define CI(x, y, r) (&(shape){S_CIRCLE, x, y, 0, 0, r, 0, 0})
#define CA(x0, y0, x1, y1, r) (&(shape){S_CAPSULE, x0, y0, x1, y1, r, 0, 0})
#define RI(x, y, r, w) (&(shape){S_RING, x, y, w, 0, r, 0, 0})
#define PO(p) (&(shape){S_POLY, 0, 0, 0, 0, 0, p, (int)(sizeof p / sizeof p[0])})

#define F(s, t, b) fill(c, x, y, n, s, t, b, 255)
#define FA(s, t, a) fill(c, x, y, n, s, t, t, a)

static void shadow(mgui_canvas* c, int x, int y, int n, float x0, float y0, float x1, float y1, float r) {
    FA(RR(x0 + 0.01f, y0 + 0.03f, x1 + 0.01f, y1 + 0.035f, r), 0x000000, 50);
}

static void page(mgui_canvas* c, int x, int y, int n, uint32_t edge) {
    static const vec body[] = {{0.20f, 0.06f}, {0.62f, 0.06f}, {0.80f, 0.24f}, {0.80f, 0.94f}, {0.20f, 0.94f}};
    static const vec ear[] = {{0.62f, 0.06f}, {0.80f, 0.24f}, {0.62f, 0.24f}};
    static const vec sh[] = {{0.22f, 0.09f}, {0.64f, 0.09f}, {0.82f, 0.27f}, {0.82f, 0.97f}, {0.22f, 0.97f}};
    FA(PO(sh), 0x000000, 45);
    F(PO(body), edge, edge);
    static const vec inner[] = {{0.215f, 0.075f}, {0.615f, 0.075f}, {0.785f, 0.245f}, {0.785f, 0.925f}, {0.215f, 0.925f}};
    F(PO(inner), 0xFFFFFF, 0xEDF0F5);
    F(PO(ear), 0xD5DAE3, 0xC0C7D2);
}

static void folder(mgui_canvas* c, int x, int y, int n, uint32_t t, uint32_t b, uint32_t tab) {
    shadow(c, x, y, n, 0.06f, 0.24f, 0.94f, 0.86f, 0.06f);
    F(RR(0.06f, 0.14f, 0.46f, 0.36f, 0.05f), tab, tab);
    F(RR(0.06f, 0.22f, 0.94f, 0.86f, 0.06f), tab, tab);
    F(RR(0.06f, 0.30f, 0.94f, 0.86f, 0.06f), t, b);
    FA(RR(0.08f, 0.31f, 0.92f, 0.34f, 0.015f), 0xFFFFFF, 90);
}

static void draw(mgui_canvas* c, int x, int y, int n, int icon) {
    switch (icon) {
    case MGUI_ICON_FOLDER:
        folder(c, x, y, n, 0xF8CF5A, 0xE9A92C, 0xD99A26);
        break;
    case MGUI_ICON_FOLDER_OPEN:
        folder(c, x, y, n, 0xF8CF5A, 0xE9A92C, 0xD99A26);
        F(RR(0.16f, 0.24f, 0.84f, 0.50f, 0.02f), 0xFFFFFF, 0xF0F0F0);
        {
            static const vec front[] = {{0.12f, 0.42f}, {0.98f, 0.42f}, {0.88f, 0.86f}, {0.06f, 0.86f}};
            F(PO(front), 0xFBDB78, 0xEDB23A);
        }
        break;
    case MGUI_ICON_HOME:
        folder(c, x, y, n, 0x7FB2F0, 0x3F7FD0, 0x356FBA);
        {
            static const vec roof[] = {{0.50f, 0.38f}, {0.70f, 0.56f}, {0.30f, 0.56f}};
            F(PO(roof), 0xFFFFFF, 0xFFFFFF);
            F(RR(0.35f, 0.55f, 0.65f, 0.76f, 0.01f), 0xFFFFFF, 0xFFFFFF);
            F(RR(0.46f, 0.63f, 0.54f, 0.76f, 0.005f), 0x3F7FD0, 0x3F7FD0);
        }
        break;
    case MGUI_ICON_FILE:
        page(c, x, y, n, 0x9AA3B2);
        break;
    case MGUI_ICON_TEXT:
        page(c, x, y, n, 0x9AA3B2);
        for (int i = 0; i < 6; i++) {
            float yy = 0.34f + i * 0.09f, x1 = (i % 3 == 2) ? 0.55f : 0.70f;
            F(CA(0.30f, yy, x1, yy, 0.018f), 0x6A86B8, 0x6A86B8);
        }
        break;
    case MGUI_ICON_CODE:
        page(c, x, y, n, 0x9AA3B2);
        F(CA(0.42f, 0.44f, 0.32f, 0.56f, 0.03f), 0x7B4FC0, 0x7B4FC0);
        F(CA(0.32f, 0.56f, 0.42f, 0.68f, 0.03f), 0x7B4FC0, 0x7B4FC0);
        F(CA(0.58f, 0.44f, 0.68f, 0.56f, 0.03f), 0x7B4FC0, 0x7B4FC0);
        F(CA(0.68f, 0.56f, 0.58f, 0.68f, 0.03f), 0x7B4FC0, 0x7B4FC0);
        break;
    case MGUI_ICON_IMAGE:
        page(c, x, y, n, 0x9AA3B2);
        F(RR(0.28f, 0.36f, 0.72f, 0.80f, 0.03f), 0x8EC5F5, 0xD6ECFF);
        F(CI(0.60f, 0.47f, 0.05f), 0xFFC93C, 0xFFC93C);
        {
            static const vec hill[] = {{0.40f, 0.52f}, {0.58f, 0.80f}, {0.28f, 0.80f}, {0.28f, 0.70f}};
            static const vec hill2[] = {{0.58f, 0.60f}, {0.72f, 0.74f}, {0.72f, 0.80f}, {0.46f, 0.80f}};
            F(PO(hill), 0x4FA35A, 0x3C8746);
            F(PO(hill2), 0x6CBF6A, 0x4FA35A);
        }
        break;
    case MGUI_ICON_ARCHIVE:
        page(c, x, y, n, 0x9AA3B2);
        for (int i = 0; i < 5; i++) F(RR(0.46f + (i & 1) * 0.04f, 0.10f + i * 0.08f, 0.50f + (i & 1) * 0.04f, 0.16f + i * 0.08f, 0.005f), 0x707888, 0x707888);
        F(RR(0.42f, 0.52f, 0.58f, 0.70f, 0.03f), 0xA0A8B8, 0x707888);
        break;
    case MGUI_ICON_LINK:
        page(c, x, y, n, 0x9AA3B2);
        F(RR(0.20f, 0.66f, 0.46f, 0.92f, 0.04f), 0xFFFFFF, 0xFFFFFF);
        F(CA(0.27f, 0.85f, 0.39f, 0.73f, 0.025f), 0x3A72C0, 0x3A72C0);
        F(CA(0.31f, 0.73f, 0.39f, 0.73f, 0.025f), 0x3A72C0, 0x3A72C0);
        F(CA(0.39f, 0.73f, 0.39f, 0.81f, 0.025f), 0x3A72C0, 0x3A72C0);
        break;
    case MGUI_ICON_EXEC:
        shadow(c, x, y, n, 0.10f, 0.14f, 0.90f, 0.86f, 0.08f);
        F(RR(0.10f, 0.14f, 0.90f, 0.86f, 0.08f), 0x5E6B80, 0x3B4558);
        F(RR(0.14f, 0.28f, 0.86f, 0.82f, 0.04f), 0xF4F6FA, 0xDCE1EA);
        F(CI(0.18f, 0.21f, 0.025f), 0xFF6B5E, 0xFF6B5E);
        F(CI(0.25f, 0.21f, 0.025f), 0xFFC23C, 0xFFC23C);
        F(CI(0.32f, 0.21f, 0.025f), 0x4CC66A, 0x4CC66A);
        {
            static const vec play[] = {{0.42f, 0.40f}, {0.64f, 0.55f}, {0.42f, 0.70f}};
            F(PO(play), 0x3A72C0, 0x2A5AA0);
        }
        break;
    case MGUI_ICON_TERMINAL:
        shadow(c, x, y, n, 0.08f, 0.12f, 0.92f, 0.88f, 0.09f);
        F(RR(0.08f, 0.12f, 0.92f, 0.88f, 0.09f), 0x3A404C, 0x1C2028);
        F(RR(0.08f, 0.12f, 0.92f, 0.26f, 0.09f), 0x59606E, 0x4A505C);
        F(RR(0.08f, 0.20f, 0.92f, 0.26f, 0.0f), 0x4A505C, 0x4A505C);
        F(CI(0.16f, 0.19f, 0.025f), 0xFF6B5E, 0xFF6B5E);
        F(CI(0.23f, 0.19f, 0.025f), 0xFFC23C, 0xFFC23C);
        F(CI(0.30f, 0.19f, 0.025f), 0x4CC66A, 0x4CC66A);
        F(CA(0.22f, 0.42f, 0.36f, 0.53f, 0.035f), 0x6CE38A, 0x6CE38A);
        F(CA(0.36f, 0.53f, 0.22f, 0.64f, 0.035f), 0x6CE38A, 0x6CE38A);
        F(CA(0.44f, 0.68f, 0.66f, 0.68f, 0.035f), 0xE8ECF2, 0xE8ECF2);
        break;
    case MGUI_ICON_EDITOR:
        page(c, x, y, n, 0x9AA3B2);
        for (int i = 0; i < 4; i++) F(CA(0.30f, 0.34f + i * 0.09f, 0.62f - (i == 3) * 0.14f, 0.34f + i * 0.09f, 0.018f), 0x9AA8C0, 0x9AA8C0);
        F(CA(0.82f, 0.38f, 0.46f, 0.80f, 0.065f), 0xF7B733, 0xE3901B);
        F(CA(0.82f, 0.38f, 0.76f, 0.45f, 0.065f), 0xF08080, 0xD86060);
        {
            static const vec tip[] = {{0.41f, 0.75f}, {0.51f, 0.84f}, {0.38f, 0.90f}};
            F(PO(tip), 0xF2D9B0, 0xF2D9B0);
        }
        F(CI(0.385f, 0.885f, 0.018f), 0x303030, 0x303030);
        break;
    case MGUI_ICON_FILES:
        folder(c, x, y, n, 0x7FB2F0, 0x3F7FD0, 0x356FBA);
        F(RI(0.48f, 0.56f, 0.12f, 0.035f), 0xFFFFFF, 0xFFFFFF);
        F(CA(0.57f, 0.65f, 0.70f, 0.78f, 0.045f), 0xFFFFFF, 0xFFFFFF);
        break;
    case MGUI_ICON_INFO:
        shadow(c, x, y, n, 0.08f, 0.08f, 0.92f, 0.92f, 0.42f);
        F(CI(0.50f, 0.50f, 0.42f), 0x5A9CEB, 0x2B63B8);
        FA(CI(0.50f, 0.36f, 0.30f), 0xFFFFFF, 30);
        F(CI(0.50f, 0.29f, 0.06f), 0xFFFFFF, 0xFFFFFF);
        F(CA(0.50f, 0.45f, 0.50f, 0.72f, 0.055f), 0xFFFFFF, 0xFFFFFF);
        break;
    case MGUI_ICON_DEMO:
        shadow(c, x, y, n, 0.08f, 0.10f, 0.92f, 0.90f, 0.12f);
        F(RR(0.08f, 0.10f, 0.92f, 0.90f, 0.12f), 0x2E3440, 0x1E222A);
        F(CI(0.35f, 0.36f, 0.14f), 0xFF7A59, 0xE8503A);
        F(RR(0.52f, 0.50f, 0.80f, 0.78f, 0.04f), 0x5AC8FA, 0x2E9BD6);
        {
            static const vec tri[] = {{0.34f, 0.52f}, {0.52f, 0.80f}, {0.16f, 0.80f}};
            F(PO(tri), 0x8EE07A, 0x52B04A);
        }
        F(CI(0.68f, 0.32f, 0.07f), 0xFFD24A, 0xF0B020);
        break;
    case MGUI_ICON_DISK:
        shadow(c, x, y, n, 0.08f, 0.28f, 0.92f, 0.74f, 0.07f);
        F(RR(0.08f, 0.28f, 0.92f, 0.74f, 0.07f), 0xC9CFD8, 0x8F98A6);
        F(RR(0.12f, 0.56f, 0.88f, 0.70f, 0.04f), 0x6F7886, 0x5A6270);
        F(CI(0.78f, 0.63f, 0.035f), 0x6CE38A, 0x4CC66A);
        for (int i = 0; i < 4; i++) F(CA(0.20f + i * 0.08f, 0.60f, 0.20f + i * 0.08f, 0.66f, 0.012f), 0x9AA2AE, 0x9AA2AE);
        FA(RR(0.10f, 0.30f, 0.90f, 0.34f, 0.02f), 0xFFFFFF, 90);
        break;
    case MGUI_ICON_COMPUTER:
        shadow(c, x, y, n, 0.06f, 0.10f, 0.94f, 0.70f, 0.05f);
        F(RR(0.06f, 0.10f, 0.94f, 0.70f, 0.05f), 0x4A5160, 0x2C313B);
        F(RR(0.10f, 0.14f, 0.90f, 0.64f, 0.02f), 0x4F8FE0, 0x1F4F98);
        FA(RR(0.10f, 0.14f, 0.90f, 0.30f, 0.02f), 0xFFFFFF, 40);
        F(RR(0.42f, 0.70f, 0.58f, 0.82f, 0.0f), 0x8A92A0, 0x6A7280);
        F(RR(0.28f, 0.82f, 0.72f, 0.88f, 0.03f), 0xA8AFBA, 0x7A8290);
        break;
    case MGUI_ICON_SETTINGS:
        for (int i = 0; i < 8; i++) {
            float a = i * 3.14159265f / 4, ca = cosf(a), sa = sinf(a);
            F(CA(0.50f + ca * 0.26f, 0.50f + sa * 0.26f, 0.50f + ca * 0.36f, 0.50f + sa * 0.36f, 0.07f), 0x8C95A5, 0x5C6575);
        }
        F(CI(0.50f, 0.50f, 0.30f), 0x9AA3B3, 0x5C6575);
        F(CI(0.50f, 0.50f, 0.12f), 0xECEFF4, 0xD0D5DE);
        break;
    case MGUI_ICON_TRASH:
        shadow(c, x, y, n, 0.22f, 0.26f, 0.78f, 0.92f, 0.05f);
        F(RR(0.22f, 0.26f, 0.78f, 0.92f, 0.05f), 0xB8C0CC, 0x8A93A2);
        F(RR(0.16f, 0.18f, 0.84f, 0.26f, 0.03f), 0x9AA3B2, 0x7A8392);
        F(RR(0.40f, 0.11f, 0.60f, 0.19f, 0.03f), 0x7A8392, 0x7A8392);
        for (int i = 0; i < 3; i++) F(CA(0.36f + i * 0.14f, 0.36f, 0.36f + i * 0.14f, 0.82f, 0.025f), 0x6F7888, 0x6F7888);
        break;
    case MGUI_ICON_UP:
        F(CA(0.50f, 0.22f, 0.50f, 0.80f, 0.07f), 0x4A5568, 0x4A5568);
        F(CA(0.50f, 0.22f, 0.24f, 0.48f, 0.07f), 0x4A5568, 0x4A5568);
        F(CA(0.50f, 0.22f, 0.76f, 0.48f, 0.07f), 0x4A5568, 0x4A5568);
        break;
    case MGUI_ICON_BACK:
        F(CA(0.22f, 0.50f, 0.80f, 0.50f, 0.07f), 0x4A5568, 0x4A5568);
        F(CA(0.22f, 0.50f, 0.48f, 0.24f, 0.07f), 0x4A5568, 0x4A5568);
        F(CA(0.22f, 0.50f, 0.48f, 0.76f, 0.07f), 0x4A5568, 0x4A5568);
        break;
    case MGUI_ICON_FORWARD:
        F(CA(0.20f, 0.50f, 0.78f, 0.50f, 0.07f), 0x4A5568, 0x4A5568);
        F(CA(0.78f, 0.50f, 0.52f, 0.24f, 0.07f), 0x4A5568, 0x4A5568);
        F(CA(0.78f, 0.50f, 0.52f, 0.76f, 0.07f), 0x4A5568, 0x4A5568);
        break;
    case MGUI_ICON_LOGOUT:  /* a door frame and an arrow leaving it */
        F(CA(0.20f, 0.16f, 0.20f, 0.84f, 0.06f), 0xE8ECF2, 0xE8ECF2);
        F(CA(0.20f, 0.16f, 0.50f, 0.16f, 0.06f), 0xE8ECF2, 0xE8ECF2);
        F(CA(0.20f, 0.84f, 0.50f, 0.84f, 0.06f), 0xE8ECF2, 0xE8ECF2);
        F(CA(0.40f, 0.50f, 0.84f, 0.50f, 0.06f), 0x8FD3FF, 0x8FD3FF);
        F(CA(0.84f, 0.50f, 0.68f, 0.34f, 0.06f), 0x8FD3FF, 0x8FD3FF);
        F(CA(0.84f, 0.50f, 0.68f, 0.66f, 0.06f), 0x8FD3FF, 0x8FD3FF);
        break;
    case MGUI_ICON_POWER:
        F(RI(0.50f, 0.54f, 0.30f, 0.06f), 0xFF8A80, 0xFF8A80);
        F(RR(0.38f, 0.10f, 0.62f, 0.40f, 0.0f), 0x2A2E38, 0x2A2E38);
        F(CA(0.50f, 0.14f, 0.50f, 0.50f, 0.06f), 0xFF8A80, 0xFF8A80);
        break;
    case MGUI_ICON_MOS:
        F(RR(0.06f, 0.06f, 0.94f, 0.94f, 0.22f), 0x5A9CEB, 0x2B5FAF);
        FA(RR(0.06f, 0.06f, 0.94f, 0.46f, 0.22f), 0xFFFFFF, 36);
        F(CA(0.26f, 0.72f, 0.26f, 0.30f, 0.06f), 0xFFFFFF, 0xFFFFFF);
        F(CA(0.26f, 0.30f, 0.50f, 0.56f, 0.06f), 0xFFFFFF, 0xFFFFFF);
        F(CA(0.50f, 0.56f, 0.74f, 0.30f, 0.06f), 0xFFFFFF, 0xFFFFFF);
        F(CA(0.74f, 0.30f, 0.74f, 0.72f, 0.06f), 0xFFFFFF, 0xFFFFFF);
        break;
    default:
        F(RR(0.10f, 0.10f, 0.90f, 0.90f, 0.14f), 0x5A8AD0, 0x2F5F9F);
        break;
    }
}

void mgui_icon(mgui_canvas* c, int x, int y, int size, int icon) {
    if (size < 8 || !c->px) return;
    draw(c, x, y, size, icon);
}

void mgui_icon_letter(mgui_canvas* c, int x, int y, int size, const char* name, uint32_t color) {
    int n = size;
    F(RR(0.10f, 0.10f, 0.90f, 0.90f, 0.18f), color | 0x202020, color);
    FA(RR(0.10f, 0.10f, 0.90f, 0.46f, 0.18f), 0xFFFFFF, 36);
    static mgui_font* f;
    static int fpx;
    if (!f || fpx != size / 2) { fpx = size / 2; f = mgui_font_open(MGUI_FONT_SANS_BOLD, fpx); }
    char letter[2] = {(char)toupper((unsigned char)(name && *name ? *name : '?')), 0};
    mgui_draw_text(c, f, x + (size - mgui_text_width(f, letter)) / 2, y + (size - mgui_font_height(f)) / 2, letter, 0xFFFFFF);
}

static const struct { const char* name; int icon; } k_names[] = {
    {"folder", MGUI_ICON_FOLDER}, {"folder-open", MGUI_ICON_FOLDER_OPEN}, {"home", MGUI_ICON_HOME},
    {"file", MGUI_ICON_FILE}, {"text", MGUI_ICON_TEXT}, {"code", MGUI_ICON_CODE}, {"image", MGUI_ICON_IMAGE}, {"viewer", MGUI_ICON_IMAGE},
    {"archive", MGUI_ICON_ARCHIVE}, {"link", MGUI_ICON_LINK}, {"exec", MGUI_ICON_EXEC},
    {"terminal", MGUI_ICON_TERMINAL}, {"editor", MGUI_ICON_EDITOR}, {"files", MGUI_ICON_FILES},
    {"info", MGUI_ICON_INFO}, {"sysinfo", MGUI_ICON_INFO}, {"demo", MGUI_ICON_DEMO}, {"disk", MGUI_ICON_DISK},
    {"computer", MGUI_ICON_COMPUTER}, {"settings", MGUI_ICON_SETTINGS}, {"trash", MGUI_ICON_TRASH},
    {"up", MGUI_ICON_UP}, {"back", MGUI_ICON_BACK}, {"forward", MGUI_ICON_FORWARD},
    {"logout", MGUI_ICON_LOGOUT}, {"power", MGUI_ICON_POWER}, {"mos", MGUI_ICON_MOS},
};

int mgui_icon_by_name(const char* name) {
    if (!name) return -1;
    const char* base = strrchr(name, '/');
    base = base ? base + 1 : name;
    for (size_t i = 0; i < sizeof k_names / sizeof k_names[0]; i++)
        if (!strcmp(base, k_names[i].name)) return k_names[i].icon;
    return -1;
}

static int ext_is(const char* ext, const char* const* list) {
    for (; *list; list++)
        if (!strcasecmp(ext, *list)) return 1;
    return 0;
}

int mgui_icon_for_file(const char* name, int is_dir, int is_exec, int is_link) {
    if (is_dir) return MGUI_ICON_FOLDER;
    if (is_link) return MGUI_ICON_LINK;
    const char* dot = strrchr(name, '.');
    const char* ext = dot && dot != name ? dot + 1 : "";
    static const char* const text[] = {"txt", "md", "conf", "cfg", "ini", "log", "csv", "json", "xml", "html", "htm", "1", "rst", 0};
    static const char* const code[] = {"c", "h", "cpp", "cc", "hpp", "cxx", "py", "sh", "s", "asm", "js", "rs", "go", "mk", "ld", 0};
    static const char* const image[] = {"bmp", "png", "jpg", "jpeg", "gif", "ppm", "tga", "ico", "svg", 0};
    static const char* const archive[] = {"tar", "gz", "zip", "xz", "bz2", "zst", "img", "iso", 0};
    if (ext_is(ext, text) || !strcmp(name, "Makefile") || !strncasecmp(name, "README", 6)) return MGUI_ICON_TEXT;
    if (ext_is(ext, code)) return MGUI_ICON_CODE;
    if (ext_is(ext, image)) return MGUI_ICON_IMAGE;
    if (ext_is(ext, archive)) return MGUI_ICON_ARCHIVE;
    if (is_exec || !strcasecmp(ext, "elf")) return MGUI_ICON_EXEC;
    return MGUI_ICON_FILE;
}
