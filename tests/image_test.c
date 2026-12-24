/* Host test for libgui/image.c: decode every file in DIR/list.txt and compare with the RGBA
 * reference Pillow wrote next to it. Lossless formats must match
 * exactly; JPEG may differ by a few levels, since libjpeg uses an integer IDCT and ours is float. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

uint32_t* mgui_image_load(const char* path, int* w, int* h);
uint32_t* mgui_image_decode(const void* data, size_t len, int* w, int* h);
uint32_t* mgui_image_scale(const uint32_t* src, int sw, int sh, int dw, int dh);
const char* mgui_image_error(void);

static const char* path_list(const char* dir, char* p, size_t n) {
    snprintf(p, n, "%s/list.txt", dir);
    return p;
}

int main(int argc, char** argv) {
    const char* dir = argc > 1 ? argv[1] : "tests/images";
    char path[512], name[128];
    int ew, eh, fails = 0, n = 0;
    snprintf(path, sizeof path, "%s/list.txt", dir);
    FILE* l = fopen(path, "r");
    if (!l) { perror(path); return 2; }
    while (fscanf(l, "%127s %d %d", name, &ew, &eh) == 3) {
        n++;
        snprintf(path, sizeof path, "%s/%s", dir, name);
        int w, h;
        uint32_t* px = mgui_image_load(path, &w, &h);
        if (!px) { printf("HTEST image %s FAIL %s\n", name, mgui_image_error()); fails++; continue; }
        if (w != ew || h != eh) { printf("HTEST image %s FAIL size %dx%d, want %dx%d\n", name, w, h, ew, eh); fails++; free(px); continue; }
        snprintf(path, sizeof path, "%s/%s.rgba", dir, name);
        FILE* r = fopen(path, "rb");
        uint8_t* ref = malloc((size_t)w * h * 4);
        if (!r || fread(ref, 4, (size_t)w * h, r) != (size_t)w * h) { printf("FAIL %s: no reference\n", name); return 2; }
        fclose(r);
        int lossy = strstr(name, ".jpg") != 0;
        long maxd = 0;
        double sum = 0;
        for (long i = 0; i < (long)w * h; i++) {
            uint32_t p = px[i];
            int got[4] = {(int)(p >> 16 & 255), (int)(p >> 8 & 255), (int)(p & 255), (int)(p >> 24)};
            for (int c = 0; c < 4; c++) {
                long d = labs((long)got[c] - ref[i * 4 + c]);
                if (d > maxd) maxd = d;
                sum += d;
            }
        }
        double mean = sum / ((double)w * h * 4);
        int ok = !lossy ? maxd == 0 : maxd <= 4 && mean < 0.1;
        printf("HTEST image %s %s max %ld mean %.3f\n", name, ok ? "PASS" : "FAIL", maxd, mean);
        if (!ok) fails++;
        free(ref);
        free(px);
    }
    fclose(l);
    /* damaged files: every fixture cut short and with bytes overwritten must decode or fail
     * cleanly (run under -fsanitize=address to catch out-of-bounds access) */
    l = fopen(path_list(dir, path, sizeof path), "r");
    unsigned seed = 12345;
    long tries = 0;
    while (l && fscanf(l, "%127s %d %d", name, &ew, &eh) == 3) {
        snprintf(path, sizeof path, "%s/%s", dir, name);
        FILE* f = fopen(path, "rb");
        static uint8_t buf[1 << 20], bad[1 << 20];
        size_t len = f ? fread(buf, 1, sizeof buf, f) : 0;
        if (f) fclose(f);
        for (int k = 0; k < 60; k++) {
            size_t n2 = k < 20 ? len * k / 20 : len;
            memcpy(bad, buf, n2);
            if (k >= 20)
                for (int m = 0; m < 1 + k % 7; m++) {
                    seed = seed * 1103515245 + 12345;
                    size_t at = 2 + (seed >> 8) % (len - 2);
                    bad[at] = (uint8_t)(seed >> 3);
                }
            int w, h;
            free(mgui_image_decode(bad, n2, &w, &h));
            tries++;
        }
    }
    if (l) fclose(l);
    printf("HTEST image damaged_files PASS %ld decodes\n", tries);
    /* scaler: a flat image stays flat both ways, and a 2:1 shrink averages pairs */
    uint32_t flat[16];
    for (int i = 0; i < 16; i++) flat[i] = 0xFF336699;
    uint32_t* up = mgui_image_scale(flat, 4, 4, 13, 7), *dn = mgui_image_scale(flat, 4, 4, 3, 1);
    int sc = 1;
    for (int i = 0; i < 13 * 7; i++) sc &= up[i] == 0xFF336699;
    for (int i = 0; i < 3; i++) sc &= dn[i] == 0xFF336699;
    uint32_t pair[2] = {0xFF000000, 0xFFFEFEFE};
    uint32_t* half = mgui_image_scale(pair, 2, 1, 1, 1);
    sc &= half[0] == 0xFF7F7F7F;
    free(up);
    free(dn);
    free(half);
    printf("HTEST image scale %s\n", sc ? "PASS" : "FAIL");
    fails += !sc;
    fprintf(stderr, "%d of %d failed\n", fails, n + 1);
    return fails != 0;
}
