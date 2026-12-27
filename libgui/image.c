/* Image files for libgui: PNG, JPEG, BMP and PPM/PGM decoders and a scaler.
 * Written from the format specifications (PNG: ISO/IEC 15948 and RFC 1950/1951 for zlib and
 * deflate; JPEG: ITU-T T.81; BMP: the Windows bitmap headers; Netpbm). Standard C only, so the
 * host test program can build it too.
 *
 *   PNG   every colour type and bit depth, palettes, tRNS transparency, Adam7 interlacing
 *   JPEG  baseline, extended and progressive Huffman; grey, YCbCr, RGB, CMYK and YCCK (Adobe);
 *         any sampling factors; restart markers. No arithmetic coding, no 12-bit or lossless.
 *   BMP   1, 4, 8, 16, 24 and 32 bits per pixel, uncompressed or bit fields; RLE4/RLE8
 *   PPM   P2, P3, P5, P6 (and P1/P4 bitmaps)
 *
 * Pixels come out as 0xAARRGGBB, rows top to bottom. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
/* no MOS headers: the host test builds this file on its own */

static __thread const char* g_err = "";   /* per thread */
const char* mgui_image_error(void) { return g_err; }

#define FAIL(msg) do { g_err = (msg); goto fail; } while (0)
#define LIMIT_PIXELS (64u * 1024 * 1024)   /* refuse anything above 64 Mpixel */

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
#define ARGB(a, r, g, b) ((uint32_t)(a) << 24 | (uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))

static int size_ok(long w, long h) { return w > 0 && h > 0 && w <= 65535 && h <= 65535 && (uint64_t)w * h <= LIMIT_PIXELS; }

/* ================================================================ inflate (RFC 1951) */
typedef struct {
    const uint8_t *p, *end;
    uint32_t bitbuf;
    int bitcnt;
    uint8_t *out;
    size_t outlen, outcap;
    int err;
} inflater;

typedef struct {
    uint16_t count[16];
    uint16_t symbol[320];
} huff;

static int zbits(inflater* s, int need) {
    while (s->bitcnt < need) {
        if (s->p >= s->end) { s->err = 1; return 0; }
        s->bitbuf |= (uint32_t)*s->p++ << s->bitcnt;
        s->bitcnt += 8;
    }
    int v = (int)(s->bitbuf & ((1u << need) - 1));
    s->bitbuf >>= need;
    s->bitcnt -= need;
    return v;
}

/* canonical Huffman codes from code lengths; returns 0, or -1 if over-subscribed */
static int zbuild(huff* h, const uint8_t* len, int n) {
    uint16_t offs[16];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int l = 1; l < 16; l++) {
        left <<= 1;
        left -= h->count[l];
        if (left < 0) return -1;
    }
    offs[1] = 0;
    for (int l = 1; l < 15; l++) offs[l + 1] = offs[l] + h->count[l];
    for (int i = 0; i < n; i++)
        if (len[i]) h->symbol[offs[len[i]]++] = (uint16_t)i;
    return 0;
}

static int zdecode(inflater* s, const huff* h) {
    int code = 0, first = 0, index = 0;
    for (int l = 1; l < 16; l++) {
        code |= zbits(s, 1);
        if (s->err) return -1;
        int count = h->count[l];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    s->err = 1;
    return -1;
}

static int zput(inflater* s, uint8_t b) {
    if (s->outlen == s->outcap) { s->err = 1; return -1; }
    s->out[s->outlen++] = b;
    return 0;
}

static const uint16_t k_lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                     35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t k_lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t k_dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513,
                                     769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t k_dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static int zcodes(inflater* s, const huff* lit, const huff* dist) {
    for (;;) {
        int sym = zdecode(s, lit);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (zput(s, (uint8_t)sym)) return -1;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym >= 29) return -1;
            int len = k_lbase[sym] + zbits(s, k_lext[sym]);
            int ds = zdecode(s, dist);
            if (ds < 0 || ds >= 30) return -1;
            size_t d = k_dbase[ds] + zbits(s, k_dext[ds]);
            if (s->err || d > s->outlen) return -1;
            if (s->outlen + len > s->outcap) { s->err = 1; return -1; }
            uint8_t* o = s->out + s->outlen;
            for (int i = 0; i < len; i++) o[i] = o[(ptrdiff_t)i - (ptrdiff_t)d];
            s->outlen += len;
        }
    }
}

static int zinflate(inflater* s) {
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    huff lit, dist;
    uint8_t len[320];
    int last;
    do {
        last = zbits(s, 1);
        int type = zbits(s, 2);
        if (s->err) return -1;
        if (type == 0) {                       /* stored */
            s->bitbuf = 0;
            s->bitcnt = 0;
            if (s->end - s->p < 4) return -1;
            unsigned n = le16(s->p);
            if ((uint16_t)~n != le16(s->p + 2)) return -1;
            s->p += 4;
            if ((size_t)(s->end - s->p) < n || s->outlen + n > s->outcap) return -1;
            memcpy(s->out + s->outlen, s->p, n);
            s->outlen += n;
            s->p += n;
        } else if (type == 1) {                /* fixed codes */
            int i = 0;
            for (; i < 144; i++) len[i] = 8;
            for (; i < 256; i++) len[i] = 9;
            for (; i < 280; i++) len[i] = 7;
            for (; i < 288; i++) len[i] = 8;
            zbuild(&lit, len, 288);
            for (i = 0; i < 30; i++) len[i] = 5;
            zbuild(&dist, len, 30);
            if (zcodes(s, &lit, &dist)) return -1;
        } else if (type == 2) {                /* dynamic codes */
            int nlen = zbits(s, 5) + 257, ndist = zbits(s, 5) + 1, ncode = zbits(s, 4) + 4;
            if (s->err || nlen > 286 || ndist > 30) return -1;
            memset(len, 0, 19);
            for (int i = 0; i < ncode; i++) len[order[i]] = (uint8_t)zbits(s, 3);
            huff lencode;
            if (zbuild(&lencode, len, 19)) return -1;
            int i = 0;
            while (i < nlen + ndist) {
                int sym = zdecode(s, &lencode);
                if (sym < 0) return -1;
                if (sym < 16) { len[i++] = (uint8_t)sym; continue; }
                int rep, val = 0;
                if (sym == 16) {
                    if (!i) return -1;
                    val = len[i - 1];
                    rep = 3 + zbits(s, 2);
                } else if (sym == 17) rep = 3 + zbits(s, 3);
                else rep = 11 + zbits(s, 7);
                if (s->err || i + rep > nlen + ndist) return -1;
                while (rep--) len[i++] = (uint8_t)val;
            }
            if (!len[256]) return -1;
            if (zbuild(&lit, len, nlen) || zbuild(&dist, len + nlen, ndist)) return -1;
            if (zcodes(s, &lit, &dist)) return -1;
        } else return -1;
    } while (!last);
    return 0;
}

/* zlib stream into out[cap]; returns the length, or -1 */
static long zlib_decompress(const uint8_t* in, size_t n, uint8_t* out, size_t cap) {
    if (n < 2 || (in[0] & 0x0F) != 8 || (in[0] >> 4) > 7 || ((in[0] << 8) | in[1]) % 31 || (in[1] & 0x20)) return -1;
    inflater s = {in + 2, in + n, 0, 0, out, 0, cap, 0};
    if (zinflate(&s) || s.err) return -1;
    return (long)s.outlen;
}

/* ================================================================ PNG */
static uint32_t* png_decode(const uint8_t* d, size_t n, int* ow, int* oh) {
    uint8_t *idat = 0, *raw = 0;
    uint32_t* px = 0;
    size_t idat_len = 0, idat_cap = 0;
    uint32_t w = 0, h = 0;
    int depth = 0, ctype = -1, interlace = 0;
    uint8_t pal[256][4];
    int npal = 0, has_trns = 0;
    uint16_t trns[3] = {0, 0, 0};
    memset(pal, 255, sizeof pal);
    size_t pos = 8;
    for (;;) {
        if (pos + 12 > n) FAIL("PNG: truncated");
        uint32_t len = be32(d + pos);
        const uint8_t* type = d + pos + 4;
        const uint8_t* c = d + pos + 8;
        if (len > n - pos - 12) FAIL("PNG: truncated chunk");
        if (!memcmp(type, "IHDR", 4)) {
            if (len < 13) FAIL("PNG: bad header");
            w = be32(c);
            h = be32(c + 4);
            depth = c[8];
            ctype = c[9];
            interlace = c[12];
            if (!size_ok(w, h)) FAIL("PNG: bad size");
            if (c[10] || c[11] || interlace > 1) FAIL("PNG: unknown compression, filter or interlace method");
            int okd = ctype == 0 ? (depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16)
                    : ctype == 3 ? (depth == 1 || depth == 2 || depth == 4 || depth == 8)
                    : (ctype == 2 || ctype == 4 || ctype == 6) ? (depth == 8 || depth == 16) : 0;
            if (!okd) FAIL("PNG: bad colour type or depth");
        } else if (!memcmp(type, "PLTE", 4)) {
            npal = (int)(len / 3);
            if (npal > 256) npal = 256;
            for (int i = 0; i < npal; i++) {
                pal[i][0] = c[i * 3];
                pal[i][1] = c[i * 3 + 1];
                pal[i][2] = c[i * 3 + 2];
            }
        } else if (!memcmp(type, "tRNS", 4)) {
            has_trns = 1;
            if (ctype == 3) for (uint32_t i = 0; i < len && i < 256; i++) pal[i][3] = c[i];
            else if (ctype == 0 && len >= 2) trns[0] = be16(c);
            else if (ctype == 2 && len >= 6) {
                trns[0] = be16(c);
                trns[1] = be16(c + 2);
                trns[2] = be16(c + 4);
            }
        } else if (!memcmp(type, "IDAT", 4)) {
            if (idat_len + len > idat_cap) {
                size_t nc = idat_cap ? idat_cap * 2 : 65536;
                while (nc < idat_len + len) nc *= 2;
                uint8_t* t = realloc(idat, nc);
                if (!t) FAIL("PNG: out of memory");
                idat = t;
                idat_cap = nc;
            }
            memcpy(idat + idat_len, c, len);
            idat_len += len;
        } else if (!memcmp(type, "IEND", 4)) {
            break;
        } else if (!(type[0] & 0x20)) {
            FAIL("PNG: unknown critical chunk");
        }
        pos += 12 + len;
    }
    if (ctype < 0 || !idat) FAIL("PNG: no image data");
    if (ctype == 3 && !npal) FAIL("PNG: no palette");
    int ch = ctype == 0 ? 1 : ctype == 2 ? 3 : ctype == 3 ? 1 : ctype == 4 ? 2 : 4;
    int bpp = ch * depth;                      /* bits per pixel */
    int fstep = bpp >= 8 ? bpp / 8 : 1;        /* filter distance in bytes */
    static const int ax0[7] = {0, 4, 0, 2, 0, 1, 0}, ay0[7] = {0, 0, 4, 0, 2, 0, 1};
    static const int adx[7] = {8, 8, 4, 4, 2, 2, 1}, ady[7] = {8, 8, 8, 4, 4, 2, 2};
    int passes = interlace ? 7 : 1;
    size_t total = 0;
    for (int p = 0; p < passes; p++) {
        uint32_t pw = interlace ? (w - ax0[p] + adx[p] - 1) / adx[p] : w;
        uint32_t ph = interlace ? (h - ay0[p] + ady[p] - 1) / ady[p] : h;
        if (w <= (uint32_t)ax0[p] && interlace) pw = 0;
        if (h <= (uint32_t)ay0[p] && interlace) ph = 0;
        if (pw && ph) total += (size_t)ph * (1 + ((size_t)pw * bpp + 7) / 8);
    }
    raw = malloc(total + 1);
    px = malloc((size_t)w * h * 4);
    if (!raw || !px) FAIL("PNG: out of memory");
    long got = zlib_decompress(idat, idat_len, raw, total);
    if (got != (long)total) FAIL("PNG: bad compressed data");
    free(idat);
    idat = 0;
    uint8_t* row = raw;
    for (int p = 0; p < passes; p++) {
        uint32_t x0 = interlace ? ax0[p] : 0, y0 = interlace ? ay0[p] : 0;
        uint32_t dx = interlace ? adx[p] : 1, dy = interlace ? ady[p] : 1;
        if (x0 >= w || y0 >= h) continue;
        uint32_t pw = (w - x0 + dx - 1) / dx, ph = (h - y0 + dy - 1) / dy;
        size_t rb = ((size_t)pw * bpp + 7) / 8;
        uint8_t* prev = 0;
        for (uint32_t y = 0; y < ph; y++) {
            int f = row[0];
            uint8_t* r = row + 1;
            for (size_t i = 0; i < rb; i++) {
                int a = i >= (size_t)fstep ? r[i - fstep] : 0;
                int b = prev ? prev[i] : 0;
                int c = prev && i >= (size_t)fstep ? prev[i - fstep] : 0;
                switch (f) {
                case 0: break;
                case 1: r[i] += a; break;
                case 2: r[i] += b; break;
                case 3: r[i] += (a + b) >> 1; break;
                case 4: {
                    int pp = a + b - c, pa = abs(pp - a), pb = abs(pp - b), pc = abs(pp - c);
                    r[i] += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
                    break;
                }
                default: FAIL("PNG: bad filter");
                }
            }
            uint32_t* out = px + (size_t)(y0 + y * dy) * w;
            for (uint32_t x = 0; x < pw; x++) {
                uint32_t s[4];
                for (int k = 0; k < ch; k++) {
                    if (depth == 8) s[k] = r[x * ch + k];
                    else if (depth == 16) s[k] = be16(r + (x * ch + k) * 2);
                    else {
                        size_t bit = (size_t)x * depth;
                        s[k] = (r[bit >> 3] >> (8 - depth - (bit & 7))) & ((1u << depth) - 1);
                    }
                }
                uint32_t v;
                int a = 255;
                if (ctype == 3) {
                    uint32_t i = s[0];
                    v = i < (uint32_t)npal ? ARGB(pal[i][3], pal[i][0], pal[i][1], pal[i][2]) : 0;
                } else {
                    if (has_trns && ((ctype == 0 && s[0] == trns[0]) ||
                                     (ctype == 2 && s[0] == trns[0] && s[1] == trns[1] && s[2] == trns[2])))
                        a = 0;
                    uint32_t sc[4];
                    for (int k = 0; k < ch; k++)
                        sc[k] = depth == 16 ? s[k] >> 8 : depth == 8 ? s[k] : s[k] * 255 / ((1u << depth) - 1);
                    if (ctype == 0) v = ARGB(a, sc[0], sc[0], sc[0]);
                    else if (ctype == 2) v = ARGB(a, sc[0], sc[1], sc[2]);
                    else if (ctype == 4) v = ARGB(sc[1], sc[0], sc[0], sc[0]);
                    else v = ARGB(sc[3], sc[0], sc[1], sc[2]);
                }
                out[x0 + x * dx] = v;
            }
            prev = r;
            row += 1 + rb;
        }
    }
    free(raw);
    *ow = (int)w;
    *oh = (int)h;
    return px;
fail:
    free(idat);
    free(raw);
    free(px);
    return 0;
}

/* ================================================================ JPEG */
static const uint8_t k_zz[64] = {   /* zig-zag index -> natural (row-major) index */
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21,
    28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61,
    54, 47, 55, 62, 63};

typedef struct {
    uint8_t valid;
    uint8_t vals[256];
    int32_t mincode[17], maxcode[18], valptr[17];
} jhuff;

typedef struct {
    int id, h, v, tq;
    int td, ta;              /* tables of the current scan */
    int bw, bh;              /* blocks across and down (whole MCUs) */
    int16_t* coef;           /* bw * bh * 64, natural order */
    int pred;
} jcomp;

typedef struct {
    const uint8_t *p, *end;
    uint32_t buf;
    int cnt;
    int marker;              /* hit a marker inside entropy-coded data */
    uint16_t q[4][64];
    jhuff dc[4], ac[4];
    jcomp c[4];
    int nc, w, h, hmax, vmax, mcux, mcuy, progressive, restart;
    int adobe, adobe_transform, eobrun;
} jdec;

static int jbit(jdec* j) {
    if (!j->cnt) {
        int b = 0;
        if (!j->marker && j->p < j->end) {
            b = *j->p;
            if (b == 0xFF) {
                int nx = j->p + 1 < j->end ? j->p[1] : 0xD9;
                if (nx == 0) j->p += 2;
                else { j->marker = 1; b = 0; }
            } else j->p++;
        }
        j->buf = (uint32_t)b;
        j->cnt = 8;
    }
    j->cnt--;
    return (int)(j->buf >> j->cnt) & 1;
}
static int jbits(jdec* j, int n) {
    int v = 0;
    while (n--) v = v << 1 | jbit(j);
    return v;
}
static int jextend(int v, int s) { return s && v < (1 << (s - 1)) ? v - (1 << s) + 1 : v; }

static void jhuff_build(jhuff* t, const uint8_t* counts) {
    int k = 0, code = 0;
    for (int l = 1; l <= 16; l++) {
        t->valptr[l] = k;
        t->mincode[l] = code;
        code += counts[l - 1];
        k += counts[l - 1];
        t->maxcode[l] = counts[l - 1] ? code - 1 : -1;
        code <<= 1;
    }
    t->maxcode[17] = 0x7FFFFFFF;
    t->valid = 1;
}

static int jdecode(jdec* j, const jhuff* t) {
    int code = jbit(j);
    for (int l = 1; l <= 16; l++) {
        if (t->maxcode[l] >= 0 && code <= t->maxcode[l]) return t->vals[t->valptr[l] + code - t->mincode[l]];
        code = code << 1 | jbit(j);
    }
    return 0;   /* corrupt data: decode as zero rather than fail */
}

static void jrestart(jdec* j) {
    j->cnt = 0;
    if (j->marker) {
        j->marker = 0;
        if (j->p + 1 < j->end && j->p[1] >= 0xD0 && j->p[1] <= 0xD7) j->p += 2;
    } else {
        while (j->p + 1 < j->end && !(j->p[0] == 0xFF && j->p[1] >= 0xD0 && j->p[1] <= 0xD7)) j->p++;
        if (j->p + 1 < j->end) j->p += 2;
    }
    for (int i = 0; i < j->nc; i++) j->c[i].pred = 0;
    j->eobrun = 0;
}

/* next DC difference added to the predictor; damaged data cannot push it out of range */
static int jdc(jdec* j, jcomp* c) {
    int t = jdecode(j, &j->dc[c->td]);
    if (t > 11) t = 11;                         /* larger categories do not exist for 8-bit data */
    c->pred += t ? jextend(jbits(j, t), t) : 0;
    if (c->pred > 32767 || c->pred < -32768) c->pred = 0;
    return c->pred;
}

static void jblock(jdec* j, jcomp* c, int16_t* b, int ss, int se, int ah, int al) {
    if (!j->progressive) {
        b[0] = (int16_t)jdc(j, c);
        for (int k = 1; k < 64;) {
            int rs = jdecode(j, &j->ac[c->ta]), r = rs >> 4, s = rs & 15;
            if (!s) {
                if (r != 15) break;
                k += 16;
                continue;
            }
            k += r;
            if (k > 63) break;
            b[k_zz[k]] = (int16_t)jextend(jbits(j, s), s);
            k++;
        }
        return;
    }
    if (ss == 0) {                              /* DC scans */
        if (!ah) {
            b[0] = (int16_t)(jdc(j, c) * (1 << (al & 15)));
        } else if (jbit(j)) b[0] |= (int16_t)(1 << al);
        return;
    }
    if (!ah) {                                  /* AC first pass */
        if (j->eobrun) { j->eobrun--; return; }
        for (int k = ss; k <= se;) {
            int rs = jdecode(j, &j->ac[c->ta]), r = rs >> 4, s = rs & 15;
            if (!s) {
                if (r < 15) {
                    j->eobrun = (1 << r) - 1;
                    if (r) j->eobrun += jbits(j, r);
                    break;
                }
                k += 16;
                continue;
            }
            k += r;
            if (k > 63) break;
            b[k_zz[k]] = (int16_t)(jextend(jbits(j, s), s) * (1 << al));
            k++;
        }
        return;
    }
    /* AC refinement (T.81 G.1.2.3) */
    int p1 = 1 << al, m1 = -1 * (1 << al), k = ss;
    if (!j->eobrun) {
        for (; k <= se; k++) {
            int rs = jdecode(j, &j->ac[c->ta]), r = rs >> 4, s = rs & 15, val = 0;
            if (s) val = jbit(j) ? p1 : m1;
            else if (r != 15) {
                j->eobrun = 1 << r;
                if (r) j->eobrun += jbits(j, r);
                break;
            }
            do {
                int16_t* t = &b[k_zz[k]];
                if (*t) {
                    if (jbit(j) && !(*t & p1)) *t = (int16_t)(*t >= 0 ? *t + p1 : *t + m1);
                } else if (--r < 0) break;
                k++;
            } while (k <= se);
            if (val && k <= 63) b[k_zz[k]] = (int16_t)val;
        }
    }
    if (j->eobrun) {
        for (; k <= se; k++) {
            int16_t* t = &b[k_zz[k]];
            if (*t && jbit(j) && !(*t & p1)) *t = (int16_t)(*t >= 0 ? *t + p1 : *t + m1);
        }
        j->eobrun--;
    }
}

static void jscan(jdec* j, jcomp** sc, int ns, int ss, int se, int ah, int al) {
    j->buf = 0;
    j->cnt = 0;
    j->marker = 0;
    j->eobrun = 0;
    for (int i = 0; i < j->nc; i++) j->c[i].pred = 0;
    int todo = j->restart, n = 0;
    if (ns == 1) {                              /* non-interleaved: the component's own block grid */
        jcomp* c = sc[0];
        int bw = (int)(((long)j->w * c->h / j->hmax + 7) / 8), bh = (int)(((long)j->h * c->v / j->vmax + 7) / 8);
        for (int y = 0; y < bh; y++)
            for (int x = 0; x < bw; x++) {
                if (todo && n++ == todo) { jrestart(j); n = 1; }
                jblock(j, c, c->coef + ((size_t)y * c->bw + x) * 64, ss, se, ah, al);
            }
        return;
    }
    for (int my = 0; my < j->mcuy; my++)
        for (int mx = 0; mx < j->mcux; mx++) {
            if (todo && n++ == todo) { jrestart(j); n = 1; }
            for (int i = 0; i < ns; i++) {
                jcomp* c = sc[i];
                for (int v = 0; v < c->v; v++)
                    for (int h = 0; h < c->h; h++) {
                        int bx = mx * c->h + h, by = my * c->v + v;
                        jblock(j, c, c->coef + ((size_t)by * c->bw + bx) * 64, ss, se, ah, al);
                    }
            }
        }
}

/* dequantise and inverse DCT one block into 8x8 samples */
static void jidct(const int16_t* in, const uint16_t* q, uint8_t* out, int stride) {
    static float cs[8][8];
    static int init;
    if (!init) {
        for (int x = 0; x < 8; x++)
            for (int u = 0; u < 8; u++)
                cs[x][u] = (float)((u ? 1.0 : 1.0 / sqrt(2.0)) * cos((2 * x + 1) * u * 3.14159265358979 / 16) / 2);
        init = 1;
    }
    int ac = 0;
    for (int i = 1; i < 64 && !ac; i++) ac = in[i];
    if (!ac) {                                  /* flat block: every sample is DC/8 + 128 */
        uint8_t v = clamp8((int)floorf((float)in[0] * q[0] / 8.0f + 128.5f));
        for (int y = 0; y < 8; y++) memset(out + y * stride, v, 8);
        return;
    }
    float t[64], f[64];
    for (int i = 0; i < 64; i++) f[i] = (float)in[i] * q[i];
    for (int y = 0; y < 8; y++) {               /* rows: f[v][u] -> t[v][x] */
        int nz = 0;
        for (int u = 0; u < 8 && !nz; u++) nz = f[y * 8 + u] != 0;
        if (!nz) {
            for (int x = 0; x < 8; x++) t[y * 8 + x] = 0;
            continue;
        }
        for (int x = 0; x < 8; x++) {
            float s = 0;
            for (int u = 0; u < 8; u++) s += cs[x][u] * f[y * 8 + u];
            t[y * 8 + x] = s;
        }
    }
    for (int x = 0; x < 8; x++)                 /* columns */
        for (int y = 0; y < 8; y++) {
            float s = 0;
            for (int v = 0; v < 8; v++) s += cs[y][v] * t[v * 8 + x];
            int iv = (int)(s + 128.5f);   /* negatives clamp to 0 anyway */
            out[y * stride + x] = clamp8(iv);
        }
}

/* One full-resolution row of component i. Chroma at half resolution is interpolated with the
 * triangle filter libjpeg calls "fancy upsampling" (smoother than repeating samples); other
 * ratios repeat the nearest sample. Edge samples are replicated. */
static void jupsample_row(const jdec* j, int i, const uint8_t* plane, int y, int* out) {
    const jcomp* c = &j->c[i];
    int stride = c->bw * 8;
    int cw = (int)(((long)j->w * c->h + j->hmax - 1) / j->hmax);
    int ch = (int)(((long)j->h * c->v + j->vmax - 1) / j->vmax);
    int hr = j->hmax % c->h ? 0 : j->hmax / c->h, vr = j->vmax % c->v ? 0 : j->vmax / c->v;
    if (hr == 1 && vr == 1) {
        const uint8_t* r = plane + (size_t)y * stride;
        for (int x = 0; x < j->w; x++) out[x] = r[x];
    } else if ((hr == 2 || hr == 1) && (vr == 1 || vr == 2)) {
        int cy = y / vr;
        const uint8_t* r = plane + (size_t)cy * stride;
        /* vertical: colsum = 3*this + nearer row (or 4*this when not subsampled vertically) */
        int ny = vr == 2 ? (y & 1 ? cy + 1 : cy - 1) : cy;
        if (ny < 0) ny = 0;
        if (ny >= ch) ny = ch - 1;
        const uint8_t* nr = plane + (size_t)ny * stride;
        if (hr == 1) {                          /* h1v2 */
            int bias = y & 1 ? 2 : 1;
            for (int x = 0; x < j->w; x++) out[x] = (3 * r[x] + nr[x] + bias) >> 2;
        } else if (vr == 1) {                   /* h2v1 */
            for (int x = 0; x < j->w; x++) {
                int k = x >> 1, n = x & 1 ? (k + 1 < cw ? k + 1 : k) : (k ? k - 1 : 0);
                out[x] = (3 * r[k] + r[n] + (x & 1 ? 2 : 1)) >> 2;
            }
        } else {                                /* h2v2 */
            for (int x = 0; x < j->w; x++) {
                int k = x >> 1, n = x & 1 ? (k + 1 < cw ? k + 1 : k) : (k ? k - 1 : 0);
                int a = 3 * r[k] + nr[k], b = 3 * r[n] + nr[n];
                out[x] = (3 * a + b + (x & 1 ? 7 : 8)) >> 4;
            }
        }
    } else {
        int cy = (int)((long)y * c->v / j->vmax);
        const uint8_t* r = plane + (size_t)cy * stride;
        for (int x = 0; x < j->w; x++) out[x] = r[(long)x * c->h / j->hmax];
    }
}

static uint32_t* jpeg_decode(const uint8_t* d, size_t n, int* ow, int* oh) {
    jdec* j = calloc(1, sizeof *j);
    uint8_t* planes[4] = {0, 0, 0, 0};
    uint32_t* px = 0;
    int* rows = 0;
    int frame = 0, scans = 0;
    if (!j) FAIL("JPEG: out of memory");
    j->end = d + n;
    const uint8_t* p = d + 2;
    for (;;) {
        while (p < j->end && *p != 0xFF) p++;   /* tolerate junk between segments */
        while (p < j->end && *p == 0xFF) p++;
        if (p >= j->end) break;
        int m = *p++;
        if (m == 0xD9) break;
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) continue;
        if (p + 2 > j->end) FAIL("JPEG: truncated");
        int len = be16(p);
        const uint8_t* s = p + 2;
        const uint8_t* se = p + len;
        if (len < 2 || se > j->end) FAIL("JPEG: truncated segment");
        if (m == 0xDB) {                        /* quantisation tables */
            while (s < se) {
                int pq = *s >> 4, tq = *s & 3;
                s++;
                for (int i = 0; i < 64; i++) {
                    j->q[tq][k_zz[i]] = pq ? be16(s + i * 2) : s[i];
                }
                s += pq ? 128 : 64;
            }
        } else if (m == 0xC4) {                 /* Huffman tables */
            while (s + 17 <= se) {
                int tc = *s >> 4, th = *s & 3;
                const uint8_t* counts = s + 1;
                int total = 0;
                for (int i = 0; i < 16; i++) total += counts[i];
                if (total > 256 || s + 17 + total > se) FAIL("JPEG: bad Huffman table");
                jhuff* t = tc ? &j->ac[th] : &j->dc[th];
                memcpy(t->vals, s + 17, total);
                jhuff_build(t, counts);
                s += 17 + total;
            }
        } else if (m == 0xC0 || m == 0xC1 || m == 0xC2) {
            if (frame) FAIL("JPEG: two frames");
            frame = 1;
            j->progressive = m == 0xC2;
            if (s[0] != 8) FAIL("JPEG: only 8-bit samples are supported");
            j->h = be16(s + 1);
            j->w = be16(s + 3);
            j->nc = s[5];
            if (!size_ok(j->w, j->h)) FAIL("JPEG: bad size");
            if (j->nc != 1 && j->nc != 3 && j->nc != 4) FAIL("JPEG: unsupported component count");
            j->hmax = j->vmax = 1;
            for (int i = 0; i < j->nc; i++) {
                jcomp* c = &j->c[i];
                c->id = s[6 + i * 3];
                c->h = s[7 + i * 3] >> 4;
                c->v = s[7 + i * 3] & 15;
                c->tq = s[8 + i * 3] & 3;
                if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4) FAIL("JPEG: bad sampling factors");
                if (c->h > j->hmax) j->hmax = c->h;
                if (c->v > j->vmax) j->vmax = c->v;
            }
            j->mcux = (j->w + 8 * j->hmax - 1) / (8 * j->hmax);
            j->mcuy = (j->h + 8 * j->vmax - 1) / (8 * j->vmax);
            for (int i = 0; i < j->nc; i++) {
                jcomp* c = &j->c[i];
                c->bw = j->mcux * c->h;
                c->bh = j->mcuy * c->v;
                c->coef = calloc((size_t)c->bw * c->bh, 64 * sizeof(int16_t));
                if (!c->coef) FAIL("JPEG: out of memory");
            }
        } else if (m >= 0xC3 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            FAIL("JPEG: lossless, hierarchical or arithmetic-coded files are not supported");
        } else if (m == 0xDD) {
            j->restart = be16(s);
        } else if (m == 0xEE && len >= 14 && !memcmp(s, "Adobe", 5)) {
            j->adobe = 1;
            j->adobe_transform = s[11];
        } else if (m == 0xDA) {                 /* start of scan */
            if (!frame) FAIL("JPEG: scan before frame");
            int ns = s[0];
            jcomp* sc[4];
            if (ns < 1 || ns > 4) FAIL("JPEG: bad scan");
            for (int i = 0; i < ns; i++) {
                int id = s[1 + i * 2], k;
                for (k = 0; k < j->nc && j->c[k].id != id; k++) {}
                if (k == j->nc) FAIL("JPEG: scan names an unknown component");
                sc[i] = &j->c[k];
                sc[i]->td = s[2 + i * 2] >> 4 & 3;
                sc[i]->ta = s[2 + i * 2] & 3;
            }
            const uint8_t* t = s + 1 + ns * 2;
            int ss = t[0], sse = t[1], ah = t[2] >> 4, al = t[2] & 15;
            if (!j->progressive) { ss = 0; sse = 63; ah = al = 0; }
            if (ss > 63 || sse > 63 || ss > sse) FAIL("JPEG: bad spectral selection");
            j->p = se;
            jscan(j, sc, ns, ss, sse, ah, al);
            scans++;
            p = j->marker ? j->p : j->p;        /* resume at the marker that ended the scan */
            continue;
        }
        p = se;
    }
    if (!frame || !scans) FAIL("JPEG: no image");
    /* samples per component, then colour conversion */
    for (int i = 0; i < j->nc; i++) {
        jcomp* c = &j->c[i];
        int pw = c->bw * 8;
        planes[i] = malloc((size_t)pw * c->bh * 8);
        if (!planes[i]) FAIL("JPEG: out of memory");
        for (int by = 0; by < c->bh; by++)
            for (int bx = 0; bx < c->bw; bx++)
                jidct(c->coef + ((size_t)by * c->bw + bx) * 64, j->q[c->tq], planes[i] + (size_t)by * 8 * pw + bx * 8, pw);
        free(c->coef);
        c->coef = 0;
    }
    px = malloc((size_t)j->w * j->h * 4);
    if (!px) FAIL("JPEG: out of memory");
    int rgb = j->nc == 3 && ((j->adobe && j->adobe_transform == 0) ||
                             (j->c[0].id == 'R' && j->c[1].id == 'G' && j->c[2].id == 'B'));
    rows = malloc((size_t)j->nc * j->w * sizeof(int));
    if (!rows) FAIL("JPEG: out of memory");
    for (int y = 0; y < j->h; y++) {
        for (int i = 0; i < j->nc; i++) jupsample_row(j, i, planes[i], y, rows + (size_t)i * j->w);
        for (int x = 0; x < j->w; x++) {
            int sv[4];
            for (int i = 0; i < j->nc; i++) sv[i] = rows[(size_t)i * j->w + x];
            int r, g, b;
            if (j->nc == 1) r = g = b = sv[0];
            else if (rgb) { r = sv[0]; g = sv[1]; b = sv[2]; }
            else {
                int yy = sv[0], cb = sv[1] - 128, cr = sv[2] - 128;   /* T.871, 16.16 fixed point */
                r = clamp8(yy + ((91881 * cr + 32768) >> 16));
                g = clamp8(yy + ((-22554 * cb - 46802 * cr + 32768) >> 16));
                b = clamp8(yy + ((116130 * cb + 32768) >> 16));
                if (j->nc == 4) {               /* Adobe CMYK (transform 0) or YCCK (2), stored inverted */
                    if (!j->adobe_transform) { r = sv[0]; g = sv[1]; b = sv[2]; }
                    int k = sv[3];
                    r = r * k / 255;
                    g = g * k / 255;
                    b = b * k / 255;
                }
            }
            px[(size_t)y * j->w + x] = ARGB(255, r, g, b);
        }
    }
    *ow = j->w;
    *oh = j->h;
    for (int i = 0; i < 4; i++) free(planes[i]);
    free(rows);
    free(j);
    return px;
fail:
    free(rows);
    if (j)
        for (int i = 0; i < 4; i++) free(j->c[i].coef);
    for (int i = 0; i < 4; i++) free(planes[i]);
    free(px);
    free(j);
    return 0;
}

/* ================================================================ BMP */
static int mask_shift(uint32_t m) { int s = 0; if (!m) return 0; while (!(m & 1)) { m >>= 1; s++; } return s; }
static int mask_bits(uint32_t m) { int n = 0; m >>= mask_shift(m); while (m & 1) { m >>= 1; n++; } return n; }
static uint8_t mask_get(uint32_t v, uint32_t m) {
    if (!m) return 0;
    int bits = mask_bits(m);
    uint32_t x = (v & m) >> mask_shift(m);
    return bits >= 8 ? (uint8_t)(x >> (bits - 8)) : (uint8_t)(x * 255 / ((1u << bits) - 1));
}

static uint32_t* bmp_decode(const uint8_t* d, size_t n, int* ow, int* oh) {
    uint32_t* px = 0;
    if (n < 26) FAIL("BMP: truncated");
    uint32_t off = le32(d + 10), hs = le32(d + 14);
    long w, h;
    int bpp, comp = 0, palent = 4;
    if (hs == 12) {
        w = le16(d + 18);
        h = (int16_t)le16(d + 20);
        bpp = le16(d + 24);
        palent = 3;
    } else {
        if (hs < 40 || n < 14 + 40) FAIL("BMP: bad header");
        w = (int32_t)le32(d + 18);
        h = (int32_t)le32(d + 22);
        bpp = le16(d + 28);
        comp = (int)le32(d + 30);
    }
    int topdown = h < 0;
    if (topdown) h = -h;
    if (!size_ok(w, h)) FAIL("BMP: bad size");
    uint32_t rm = 0, gm = 0, bm = 0, am = 0;
    if (comp == 3 || comp == 6) {
        if (n < 14 + 40 + 12) FAIL("BMP: truncated");
        rm = le32(d + 54);
        gm = le32(d + 58);
        bm = le32(d + 62);
        if (hs >= 56 || comp == 6) am = le32(d + 66);
    } else if (bpp == 16) { rm = 0x7C00; gm = 0x03E0; bm = 0x001F; }
    else if (bpp == 32) { rm = 0xFF0000; gm = 0xFF00; bm = 0xFF; }
    if (comp != 0 && comp != 1 && comp != 2 && comp != 3 && comp != 6) FAIL("BMP: unsupported compression");
    uint32_t pal[256];
    int npal = 0;
    if (bpp <= 8) {
        npal = hs == 12 ? 1 << bpp : (int)le32(d + 46);
        if (!npal || npal > 256) npal = 1 << bpp;
        size_t po = 14 + hs;
        for (int i = 0; i < npal; i++) {
            if (po + (size_t)i * palent + 3 > n) FAIL("BMP: truncated palette");
            const uint8_t* e = d + po + (size_t)i * palent;
            pal[i] = ARGB(255, e[2], e[1], e[0]);
        }
        for (int i = npal; i < 256; i++) pal[i] = 0xFF000000;
    } else if (bpp != 16 && bpp != 24 && bpp != 32) FAIL("BMP: unsupported depth");
    if (off >= n) FAIL("BMP: no pixel data");
    px = calloc((size_t)w * h, 4);
    if (!px) FAIL("BMP: out of memory");
    const uint8_t* src = d + off;
    size_t avail = n - off;
    if (comp == 1 || comp == 2) {               /* RLE8 / RLE4, bottom-up */
        if (comp == 1 ? bpp != 8 : bpp != 4) FAIL("BMP: bad RLE depth");
        long x = 0, y = 0;
        size_t i = 0;
        for (int k = 0; k < (int)(w * h); k++) px[k] = pal[0];
        while (i + 1 < avail && y < h) {
            int cnt = src[i], val = src[i + 1];
            i += 2;
            if (cnt) {
                for (int k = 0; k < cnt && x < w; k++, x++) {
                    int idx = comp == 1 ? val : (k & 1 ? val & 15 : val >> 4);
                    px[(size_t)(h - 1 - y) * w + x] = pal[idx];
                }
            } else if (val == 0) { x = 0; y++; }
            else if (val == 1) break;
            else if (val == 2) {
                if (i + 1 >= avail) break;
                x += src[i];
                y += src[i + 1];
                i += 2;
            } else {
                for (int k = 0; k < val; k++, x++) {
                    size_t b = comp == 1 ? i + k : i + k / 2;
                    if (b >= avail) break;
                    int idx = comp == 1 ? src[b] : (k & 1 ? src[b] & 15 : src[b] >> 4);
                    if (x < w) px[(size_t)(h - 1 - y) * w + x] = pal[idx];
                }
                size_t used = comp == 1 ? (size_t)val : ((size_t)val + 1) / 2;
                i += (used + 1) & ~(size_t)1;
            }
        }
    } else {
        size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
        if (stride * (size_t)h > avail) FAIL("BMP: truncated pixel data");
        int use_alpha = 0;
        if (bpp == 32 && am) use_alpha = 1;
        for (long y = 0; y < h; y++) {
            const uint8_t* r = src + stride * (size_t)(topdown ? y : h - 1 - y);
            uint32_t* o = px + (size_t)y * w;
            for (long x = 0; x < w; x++) {
                if (bpp <= 8) {
                    size_t bit = (size_t)x * bpp;
                    int idx = (r[bit >> 3] >> (8 - bpp - (bit & 7))) & ((1 << bpp) - 1);
                    o[x] = pal[idx];
                } else if (bpp == 24) {
                    o[x] = ARGB(255, r[x * 3 + 2], r[x * 3 + 1], r[x * 3]);
                } else {
                    uint32_t v = bpp == 16 ? le16(r + x * 2) : le32(r + x * 4);
                    o[x] = ARGB(use_alpha ? mask_get(v, am) : 255, mask_get(v, rm), mask_get(v, gm), mask_get(v, bm));
                }
            }
        }
    }
    *ow = (int)w;
    *oh = (int)h;
    return px;
fail:
    free(px);
    return 0;
}

/* ================================================================ PPM / PGM / PBM */
static long pnm_num(const uint8_t* d, size_t n, size_t* i) {
    for (;;) {
        while (*i < n && (d[*i] == ' ' || d[*i] == '\t' || d[*i] == '\n' || d[*i] == '\r')) (*i)++;
        if (*i < n && d[*i] == '#') { while (*i < n && d[*i] != '\n') (*i)++; continue; }
        break;
    }
    if (*i >= n || d[*i] < '0' || d[*i] > '9') return -1;
    long v = 0;
    while (*i < n && d[*i] >= '0' && d[*i] <= '9') { v = v * 10 + (d[*i] - '0'); (*i)++; if (v > 1000000) return -1; }
    return v;
}

static uint32_t* pnm_decode(const uint8_t* d, size_t n, int* ow, int* oh) {
    uint32_t* px = 0;
    int kind = d[1] - '0';
    size_t i = 2;
    long w = pnm_num(d, n, &i), h = pnm_num(d, n, &i);
    long maxv = kind == 1 || kind == 4 ? 1 : pnm_num(d, n, &i);
    if (!size_ok(w, h) || maxv < 1 || maxv > 65535) FAIL("PNM: bad header");
    px = malloc((size_t)w * h * 4);
    if (!px) FAIL("PNM: out of memory");
    int ch = kind == 3 || kind == 6 ? 3 : 1;
    if (kind >= 4) i++;                         /* the single whitespace before binary data */
    int wide = maxv > 255;
    for (long y = 0; y < h; y++) {
        for (long x = 0; x < w; x++) {
            long s[3];
            for (int k = 0; k < ch; k++) {
                if (kind == 4) {
                    size_t b = i + (size_t)y * ((w + 7) / 8) + x / 8;
                    if (b >= n) FAIL("PNM: truncated");
                    s[k] = !((d[b] >> (7 - x % 8)) & 1);
                } else if (kind >= 5) {
                    if (i + (wide ? 2 : 1) > n) FAIL("PNM: truncated");
                    s[k] = wide ? be16(d + i) : d[i];
                    i += wide ? 2 : 1;
                } else {
                    s[k] = pnm_num(d, n, &i);
                    if (s[k] < 0) FAIL("PNM: truncated");
                    if (kind == 1) s[k] = !s[k];
                }
                s[k] = s[k] * 255 / maxv;
            }
            px[(size_t)y * w + x] = ch == 3 ? ARGB(255, s[0], s[1], s[2]) : ARGB(255, s[0], s[0], s[0]);
        }
    }
    *ow = (int)w;
    *oh = (int)h;
    return px;
fail:
    free(px);
    return 0;
}

/* ================================================================ public */
uint32_t* mgui_image_decode(const void* data, size_t n, int* w, int* h) {
    const uint8_t* d = data;
    g_err = "";
    if (n >= 8 && !memcmp(d, "\x89PNG\r\n\x1a\n", 8)) return png_decode(d, n, w, h);
    if (n >= 4 && d[0] == 0xFF && d[1] == 0xD8) return jpeg_decode(d, n, w, h);
    if (n >= 2 && d[0] == 'B' && d[1] == 'M') return bmp_decode(d, n, w, h);
    if (n >= 3 && d[0] == 'P' && d[1] >= '1' && d[1] <= '6') return pnm_decode(d, n, w, h);
    g_err = "unknown image format";
    return 0;
}

uint32_t* mgui_image_load(const char* path, int* w, int* h) {
    FILE* f = fopen(path, "rb");
    if (!f) { g_err = "cannot open the file"; return 0; }
    size_t cap = 1 << 16, n = 0;
    uint8_t* buf = malloc(cap);
    while (buf) {
        size_t r = fread(buf + n, 1, cap - n, f);
        n += r;
        if (n < cap) break;
        if (cap >= (256u << 20)) { free(buf); buf = 0; break; }
        uint8_t* t = realloc(buf, cap * 2);
        if (!t) { free(buf); buf = 0; break; }
        buf = t;
        cap *= 2;
    }
    fclose(f);
    if (!buf) { g_err = "file too large or out of memory"; return 0; }
    uint32_t* px = mgui_image_decode(buf, n, w, h);
    free(buf);
    return px;
}

/* Resample to dw x dh: area averaging when shrinking, bilinear when enlarging (per axis). */
uint32_t* mgui_image_scale(const uint32_t* src, int sw, int sh, int dw, int dh) {
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || !size_ok(dw, dh)) return 0;
    /* horizontal pass into tmp (dw x sh, 4 channels as 16.16-free integers), then vertical */
    uint32_t* tmp = malloc((size_t)dw * sh * 4);
    uint32_t* out = malloc((size_t)dw * dh * 4);
    if (!tmp || !out) { free(tmp); free(out); return 0; }
    for (int pass = 0; pass < 2; pass++) {
        int sn = pass ? sh : sw, dn = pass ? dh : dw, lines = pass ? dw : sh;
        const uint32_t* in = pass ? tmp : src;
        uint32_t* o = pass ? out : tmp;
        size_t istep = pass ? (size_t)dw : 1, ostep = pass ? (size_t)dw : 1;
        size_t iline = pass ? 1 : (size_t)sw, oline = pass ? 1 : (size_t)dw;
        for (int l = 0; l < lines; l++) {
            const uint32_t* a = in + l * iline;
            uint32_t* b = o + l * oline;
            for (int k = 0; k < dn; k++) {
                uint32_t acc[4] = {0, 0, 0, 0};
                if (dn < sn) {                  /* shrink: weights in 1/256ths of a source pixel */
                    uint64_t s0 = (uint64_t)k * sn * 256 / dn, s1 = (uint64_t)(k + 1) * sn * 256 / dn;
                    uint64_t tw = 0;
                    uint64_t sum[4] = {0, 0, 0, 0};
                    for (uint64_t s = s0 >> 8; s < (s1 + 255) >> 8 && s < (uint64_t)sn; s++) {
                        uint64_t lo = s * 256 > s0 ? s * 256 : s0, hi = (s + 1) * 256 < s1 ? (s + 1) * 256 : s1;
                        uint64_t wgt = hi - lo;
                        uint32_t p = a[s * istep];
                        for (int c = 0; c < 4; c++) sum[c] += wgt * ((p >> (c * 8)) & 255);
                        tw += wgt;
                    }
                    for (int c = 0; c < 4; c++) acc[c] = tw ? (uint32_t)((sum[c] + tw / 2) / tw) : 0;
                } else {                        /* enlarge: bilinear between sample centres */
                    long pos = ((2L * k + 1) * sn * 256 / (2L * dn)) - 128;
                    if (pos < 0) pos = 0;
                    long i0 = pos >> 8, f = pos & 255, i1 = i0 + 1 < sn ? i0 + 1 : i0;
                    uint32_t p0 = a[i0 * istep], p1 = a[i1 * istep];
                    for (int c = 0; c < 4; c++)
                        acc[c] = (uint32_t)((((p0 >> (c * 8)) & 255) * (256 - f) + ((p1 >> (c * 8)) & 255) * f + 128) >> 8);
                }
                b[k * ostep] = acc[0] | acc[1] << 8 | acc[2] << 16 | acc[3] << 24;
            }
        }
    }
    free(tmp);
    return out;
}
