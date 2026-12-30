/* screenshot FILE.png: save what the screen shows as a PNG file (root only). On the Xperia TX
 * a PC can take one over USB without logging in: tools/mos-screenshot.ps1. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <mos/mos.h>

static uint32_t* g_px;
static unsigned g_w, g_h;

static uint32_t g_crc_table[256];
static uint32_t crc32_update(uint32_t c, const uint8_t* p, size_t n) {
    if (!g_crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            g_crc_table[i] = v;
        }
    c = ~c;
    while (n--) c = g_crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}

static void be32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static int chunk(FILE* f, const char* type, const uint8_t* data, uint32_t n) {
    uint8_t h[8];
    be32(h, n);
    memcpy(h + 4, type, 4);
    uint32_t crc = crc32_update(crc32_update(0, h + 4, 4), data, n);
    uint8_t t[4];
    be32(t, crc);
    return fwrite(h, 1, 8, f) == 8 && (!n || fwrite(data, 1, n, f) == n) && fwrite(t, 1, 4, f) == 4 ? 0 : -1;
}

/* A PNG with the image data in stored (uncompressed) deflate blocks. */
static int write_png(const char* path) {
    size_t row = 1 + (size_t)g_w * 3, raw = row * g_h;
    size_t blocks = (raw + 65534) / 65535, zn = 2 + raw + blocks * 5 + 4;
    uint8_t* z = malloc(zn);
    uint8_t* r = malloc(raw);
    if (!z || !r) { fprintf(stderr, "screenshot: out of memory\n"); return 1; }
    for (unsigned y = 0; y < g_h; y++) {
        uint8_t* d = r + y * row;
        *d++ = 0;   /* filter: none */
        for (unsigned x = 0; x < g_w; x++) {
            uint32_t p = g_px[(size_t)y * g_w + x];
            *d++ = p >> 16; *d++ = p >> 8; *d++ = p;
        }
    }
    size_t o = 0;
    z[o++] = 0x78; z[o++] = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < raw; i += 65535) {
        size_t n = raw - i < 65535 ? raw - i : 65535;
        z[o++] = i + n == raw;   /* BFINAL, BTYPE 00 */
        z[o++] = n; z[o++] = n >> 8; z[o++] = ~n; z[o++] = ~n >> 8;
        memcpy(z + o, r + i, n);
        o += n;
        for (size_t k = 0; k < n; k++) { a = (a + r[i + k]) % 65521; b = (b + a) % 65521; }
    }
    be32(z + o, b << 16 | a);
    o += 4;
    FILE* f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "screenshot: %s: %s\n", path, strerror(errno)); return 1; }
    uint8_t ihdr[13];
    be32(ihdr, g_w);
    be32(ihdr + 4, g_h);
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;   /* 8-bit RGB */
    int bad = fwrite("\x89PNG\r\n\x1a\n", 1, 8, f) != 8 || chunk(f, "IHDR", ihdr, 13) ||
              chunk(f, "IDAT", z, (uint32_t)o) || chunk(f, "IEND", 0, 0);
    if (fclose(f) || bad) { fprintf(stderr, "screenshot: %s: write failed\n", path); return 1; }
    free(z);
    free(r);
    return 0;
}

int main(int argc, char** argv) {
    if (argc != 2 || argv[1][0] == '-') {
        fprintf(stderr, "usage: screenshot FILE.png\n");
        return 2;
    }
    uint32_t wh[2];
    int r = mos_display_read(0, 0, wh);
    if (r < 0 && errno != ERANGE) { fprintf(stderr, "screenshot: %s\n", strerror(errno)); return 1; }
    g_w = wh[0];
    g_h = wh[1];
    size_t len = (size_t)g_w * g_h * 4;
    g_px = malloc(len ? len : 4);
    if (!g_px) { fprintf(stderr, "screenshot: out of memory\n"); return 1; }
    if (mos_display_read(g_px, len, wh) < 0) { fprintf(stderr, "screenshot: %s\n", strerror(errno)); return 1; }
    return write_png(argv[1]);
}
