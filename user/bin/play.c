/* play: play sound on the USB audio device (/dev/dsp: 48 kHz, 16-bit, stereo).
 *   play FILE.wav          a PCM WAV file: 8 or 16 bits, mono or stereo, any sample rate
 *   play -t HZ [MS]        a sine tone of HZ hertz for MS milliseconds (default 1000)
 * Other rates and mono are converted here (linear interpolation, mono to both channels). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <math.h>

#define OUT_RATE 48000
#define CHUNK 2048   /* output frames per write */

static int g_dsp = -1;

static void usage(void) { fprintf(stderr, "usage: play FILE.wav | play -t HZ [MS]\n"); }

static int open_dsp(void) {
    g_dsp = open("/dev/dsp", O_WRONLY);
    if (g_dsp < 0) {
        if (errno == ENODEV) fprintf(stderr, "play: no USB audio device\n");
        else if (errno == EBUSY) fprintf(stderr, "play: the audio device is in use\n");
        else fprintf(stderr, "play: /dev/dsp: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

static int put(const int16_t* frames, size_t n) {
    const char* p = (const char*)frames;
    size_t left = n * 4;
    while (left) {
        ssize_t w = write(g_dsp, p, left);
        if (w <= 0) {
            fprintf(stderr, "play: write: %s\n", w < 0 ? strerror(errno) : "device gone");
            return -1;
        }
        p += w, left -= (size_t)w;
    }
    return 0;
}

static int tone(double hz, long ms) {
    if (hz <= 0 || hz > OUT_RATE / 2 || ms <= 0) { usage(); return 2; }
    if (open_dsp()) return 1;
    static int16_t out[CHUNK * 2];
    long total = ms * (OUT_RATE / 1000), done = 0;
    double ph = 0, inc = 2 * M_PI * hz / OUT_RATE;
    while (done < total) {
        size_t n = total - done < CHUNK ? (size_t)(total - done) : CHUNK;
        for (size_t i = 0; i < n; i++) {
            int16_t v = (int16_t)(sin(ph) * 8000);
            out[2 * i] = out[2 * i + 1] = v;
            ph += inc;
            if (ph > 2 * M_PI) ph -= 2 * M_PI;
        }
        if (put(out, n)) return 1;
        done += (long)n;
    }
    fsync(g_dsp);   /* wait for the sound to be sent */
    close(g_dsp);
    return 0;
}

static uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }

/* the sample at frame f of channel c, as signed 16-bit */
static int sample(const uint8_t* d, uint32_t f, int c, int ch, int bits) {
    if (bits == 8) return ((int)d[f * ch + c] - 128) << 8;
    return (int16_t)le16(d + (f * ch + c) * 2);
}

static int wav(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "play: %s: %s\n", path, strerror(errno)); return 1; }
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t* buf = size > 12 ? malloc((size_t)size) : NULL;
    if (!buf || fread(buf, 1, (size_t)size, fp) != (size_t)size) {
        fprintf(stderr, "play: %s: cannot read it\n", path);
        fclose(fp);
        free(buf);
        return 1;
    }
    fclose(fp);
    if (memcmp(buf, "RIFF", 4) || memcmp(buf + 8, "WAVE", 4)) {
        fprintf(stderr, "play: %s: not a WAV file\n", path);
        return 1;
    }
    int fmt_ok = 0, ch = 0, bits = 0;
    uint32_t rate = 0, frames = 0;
    const uint8_t* data = NULL;
    for (long pos = 12; pos + 8 <= size;) {
        uint32_t n = le32(buf + pos + 4);
        const uint8_t* body = buf + pos + 8;
        if (n > (uint32_t)(size - pos - 8)) n = (uint32_t)(size - pos - 8);   /* truncated file */
        if (!memcmp(buf + pos, "fmt ", 4) && n >= 16) {
            fmt_ok = le16(body) == 1;
            ch = le16(body + 2), rate = le32(body + 4), bits = le16(body + 14);
        } else if (!memcmp(buf + pos, "data", 4)) {
            data = body;
            frames = ch && bits ? n / (uint32_t)(ch * bits / 8) : 0;
            break;
        }
        pos += 8 + (long)n + (n & 1);
    }
    if (!fmt_ok || (ch != 1 && ch != 2) || (bits != 8 && bits != 16) || rate < 1000 || rate > 192000 || !data) {
        fprintf(stderr, "play: %s: only PCM WAV, 8 or 16 bits, mono or stereo\n", path);
        return 1;
    }
    printf("%s: %u Hz, %d bits, %s, %u.%01u s\n", path, rate, bits, ch == 1 ? "mono" : "stereo",
           frames / rate, frames % rate * 10 / rate);
    if (open_dsp()) return 1;
    static int16_t out[CHUNK * 2];
    /* output frame k is at source position k * rate / 48000 (16.16 fixed point) */
    uint64_t step = ((uint64_t)rate << 16) / OUT_RATE, pos = 0;
    uint64_t end = (uint64_t)frames << 16;
    while (pos < end) {
        size_t n = 0;
        for (; n < CHUNK && pos < end; n++, pos += step) {
            uint32_t f = (uint32_t)(pos >> 16), g = f + 1 < frames ? f + 1 : f;
            int frac = (int)(pos & 0xFFFF);
            for (int c = 0; c < 2; c++) {
                int sc = ch == 1 ? 0 : c;
                int a = sample(data, f, sc, ch, bits), b = sample(data, g, sc, ch, bits);
                out[2 * n + c] = (int16_t)(a + (((b - a) * frac) >> 16));
            }
        }
        if (put(out, n)) return 1;
    }
    fsync(g_dsp);
    close(g_dsp);
    free(buf);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[1], "-t"))
        return tone(atof(argv[2]), argc > 3 ? atol(argv[3]) : 1000);
    if (argc != 2 || argv[1][0] == '-') { usage(); return 2; }
    return wav(argv[1]);
}
