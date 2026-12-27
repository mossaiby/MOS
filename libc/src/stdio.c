/* Buffered stdio on top of MOS file descriptors. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <ctype.h>
#include "mos_common.h"
#include "libc_internal.h"

struct _MOS_FILE {
    int fd;
    int mode;          /* _IONBF/_IOLBF/_IOFBF */
    int readable, writable;
    int eof, err;
    int ungot;         /* -1 none */
    unsigned char* buf;
    size_t size;
    size_t wpos;       /* bytes pending write */
    size_t rpos, rlen; /* read buffer window */
    int own_buf;
    __mos_lock lock;
    struct _MOS_FILE* next;
};

static unsigned char g_outbuf[BUFSIZ], g_inbuf[BUFSIZ];
static FILE g_stdin = {0, _IOLBF, 1, 0, 0, 0, -1, g_inbuf, BUFSIZ, 0, 0, 0, 0, {0}, 0};
static FILE g_stdout = {1, _IOLBF, 0, 1, 0, 0, -1, g_outbuf, BUFSIZ, 0, 0, 0, 0, {0}, 0};
static FILE g_stderr = {2, _IONBF, 0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 0, {0}, 0};
FILE* stdin = &g_stdin;
FILE* stdout = &g_stdout;
FILE* stderr = &g_stderr;
static FILE* g_open_files;
static __mos_lock g_list_lock;

void __mos_stdio_init(void) {
    if (!isatty(1)) g_stdout.mode = _IOFBF;
}

static int flush_locked(FILE* f) {
    size_t off = 0;
    while (off < f->wpos) {
        ssize_t w = write(f->fd, f->buf + off, f->wpos - off);
        if (w <= 0) {
            f->err = 1;
            f->wpos = 0;
            return EOF;
        }
        off += (size_t)w;
    }
    f->wpos = 0;
    return 0;
}

int fflush(FILE* f) {
    if (!f) {
        __mos_stdio_flush_all();
        return 0;
    }
    __mos_lock_acquire(&f->lock);
    int r = f->writable ? flush_locked(f) : 0;
    if (f->readable && f->rlen > f->rpos) { /* discard read-ahead, reposition */
        lseek(f->fd, -(off_t)(f->rlen - f->rpos), SEEK_CUR);
        f->rpos = f->rlen = 0;
    }
    __mos_lock_release(&f->lock);
    return r;
}

void __mos_stdio_flush_all(void) {
    fflush(stdout);
    fflush(stderr);
    for (FILE* f = g_open_files; f; f = f->next) fflush(f);
}

static int put_locked(FILE* f, const void* data, size_t n) {
    const unsigned char* p = (const unsigned char*)data;
    if (f->mode == _IONBF || !f->buf) {
        while (n) {
            ssize_t w = write(f->fd, p, n);
            if (w <= 0) { f->err = 1; return EOF; }
            p += w;
            n -= (size_t)w;
        }
        return 0;
    }
    while (n) {
        size_t space = f->size - f->wpos;
        size_t c = n < space ? n : space;
        memcpy(f->buf + f->wpos, p, c);
        f->wpos += c;
        int nl = f->mode == _IOLBF && memchr(p, '\n', c);
        p += c;
        n -= c;
        if (f->wpos == f->size || nl) {
            if (flush_locked(f)) return EOF;
        }
    }
    return 0;
}

static FILE* new_file(int fd, int readable, int writable) {
    FILE* f = (FILE*)calloc(1, sizeof(FILE));
    if (!f) return 0;
    f->fd = fd;
    f->readable = readable;
    f->writable = writable;
    f->ungot = -1;
    f->mode = isatty(fd) ? _IOLBF : _IOFBF;
    f->buf = (unsigned char*)malloc(BUFSIZ);
    f->size = BUFSIZ;
    f->own_buf = 1;
    if (!f->buf) f->mode = _IONBF;
    __mos_lock_acquire(&g_list_lock);
    f->next = g_open_files;
    g_open_files = f;
    __mos_lock_release(&g_list_lock);
    return f;
}

static int parse_mode(const char* m, int* rd, int* wr) {
    int plus = strchr(m, '+') != 0;
    switch (m[0]) {
    case 'r': *rd = 1; *wr = plus; return plus ? O_RDWR : O_RDONLY;
    case 'w': *wr = 1; *rd = plus; return (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
    case 'a': *wr = 1; *rd = plus; return (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
    }
    return -1;
}

FILE* fopen(const char* path, const char* mode) {
    int rd = 0, wr = 0;
    int flags = parse_mode(mode, &rd, &wr);
    if (flags < 0) { errno = EINVAL; return 0; }
    int fd = open(path, flags, 0644);
    if (fd < 0) return 0;
    FILE* f = new_file(fd, rd, wr);
    if (!f) close(fd);
    return f;
}

FILE* fdopen(int fd, const char* mode) {
    int rd = 0, wr = 0;
    if (parse_mode(mode, &rd, &wr) < 0) { errno = EINVAL; return 0; }
    return new_file(fd, rd, wr);
}

int fclose(FILE* f) {
    int r = fflush(f);
    if (f == stdin || f == stdout || f == stderr) return r;
    __mos_lock_acquire(&g_list_lock);
    for (FILE** pp = &g_open_files; *pp; pp = &(*pp)->next)
        if (*pp == f) { *pp = f->next; break; }
    __mos_lock_release(&g_list_lock);
    close(f->fd);
    if (f->own_buf) free(f->buf);
    free(f);
    return r;
}

FILE* freopen(const char* path, const char* mode, FILE* f) {
    int rd = 0, wr = 0;
    int flags = parse_mode(mode, &rd, &wr);
    fflush(f);
    if (flags < 0 || !path) { errno = EINVAL; return 0; }
    int fd = open(path, flags, 0644);
    if (fd < 0) return 0;
    if (fd != f->fd) {
        if (dup2(fd, f->fd) < 0) { close(fd); return 0; }
        close(fd);
    }
    f->readable = rd;
    f->writable = wr;
    f->ungot = -1;
    f->rpos = f->rlen = f->wpos = 0;
    f->eof = f->err = 0;
    return f;
}

int setvbuf(FILE* f, char* buf, int mode, size_t size) {
    fflush(f);
    if (f->own_buf) free(f->buf);
    f->own_buf = 0;
    f->mode = mode;
    if (mode == _IONBF) {
        f->buf = 0;
        f->size = 0;
    } else if (buf) {
        f->buf = (unsigned char*)buf;
        f->size = size;
    } else {
        f->buf = (unsigned char*)malloc(size ? size : BUFSIZ);
        f->size = size ? size : BUFSIZ;
        f->own_buf = 1;
    }
    return 0;
}

size_t fwrite(const void* p, size_t size, size_t n, FILE* f) {
    if (!size || !n) return 0;
    __mos_lock_acquire(&f->lock);
    if (f->readable && f->rlen) { f->rpos = f->rlen = 0; }
    int r = put_locked(f, p, size * n);
    __mos_lock_release(&f->lock);
    return r ? 0 : n;
}

int fputc(int c, FILE* f) {
    unsigned char ch = (unsigned char)c;
    return fwrite(&ch, 1, 1, f) == 1 ? ch : EOF;
}
int putc(int c, FILE* f) { return fputc(c, f); }
int putchar(int c) { return fputc(c, stdout); }
int fputs(const char* s, FILE* f) { return fwrite(s, 1, strlen(s), f) ? 0 : (*s ? EOF : 0); }
int puts(const char* s) {
    if (fputs(s, stdout) == EOF) return EOF;
    return fputc('\n', stdout) == EOF ? EOF : 0;
}

static int getc_locked(FILE* f) {
    if (f->ungot >= 0) {
        int c = f->ungot;
        f->ungot = -1;
        return c;
    }
    if (f->rpos >= f->rlen) {
        if (f == stdin) fflush(stdout);
        if (f->writable && f->wpos) flush_locked(f);
        unsigned char* b = f->buf;
        size_t cap = f->size;
        unsigned char one;
        if (!b) { b = &one; cap = 1; }
        ssize_t r = read(f->fd, b, cap);
        if (r <= 0) {
            if (r == 0) f->eof = 1;
            else f->err = 1;
            return EOF;
        }
        if (!f->buf) return one;
        f->rpos = 0;
        f->rlen = (size_t)r;
    }
    return f->buf[f->rpos++];
}

int fgetc(FILE* f) {
    __mos_lock_acquire(&f->lock);
    int c = getc_locked(f);
    __mos_lock_release(&f->lock);
    return c;
}
int getc(FILE* f) { return fgetc(f); }
int getchar(void) { return fgetc(stdin); }
int ungetc(int c, FILE* f) {
    if (c == EOF) return EOF;
    f->ungot = (unsigned char)c;
    f->eof = 0;
    return c;
}

size_t fread(void* p, size_t size, size_t n, FILE* f) {
    size_t total = size * n, got = 0;
    unsigned char* out = (unsigned char*)p;
    if (!total) return 0;
    __mos_lock_acquire(&f->lock);
    while (got < total) {
        if (f->rpos < f->rlen || f->ungot >= 0) {
            int c = getc_locked(f);
            out[got++] = (unsigned char)c;
            size_t avail = f->rlen - f->rpos;
            size_t c2 = total - got < avail ? total - got : avail;
            memcpy(out + got, f->buf + f->rpos, c2);
            f->rpos += c2;
            got += c2;
            continue;
        }
        if (total - got >= f->size || !f->buf) { /* large read: bypass buffer */
            if (f->writable && f->wpos) flush_locked(f);
            ssize_t r = read(f->fd, out + got, total - got);
            if (r <= 0) { if (r == 0) f->eof = 1; else f->err = 1; break; }
            got += (size_t)r;
            continue;
        }
        int c = getc_locked(f);
        if (c == EOF) break;
        out[got++] = (unsigned char)c;
    }
    __mos_lock_release(&f->lock);
    return got / size;
}

char* fgets(char* s, int n, FILE* f) {
    if (n <= 0) return 0;
    int i = 0;
    __mos_lock_acquire(&f->lock);
    while (i < n - 1) {
        int c = getc_locked(f);
        if (c == EOF) break;
        s[i++] = (char)c;
        if (c == '\n') break;
    }
    __mos_lock_release(&f->lock);
    if (i == 0) return 0;
    s[i] = 0;
    return s;
}

ssize_t getline(char** line, size_t* cap, FILE* f) {
    if (!*line || !*cap) {
        *cap = 128;
        *line = (char*)malloc(*cap);
        if (!*line) return -1;
    }
    size_t len = 0;
    for (;;) {
        int c = fgetc(f);
        if (c == EOF) break;
        if (len + 2 > *cap) {
            char* n = (char*)realloc(*line, *cap * 2);
            if (!n) return -1;
            *line = n;
            *cap *= 2;
        }
        (*line)[len++] = (char)c;
        if (c == '\n') break;
    }
    if (!len) return -1;
    (*line)[len] = 0;
    return (ssize_t)len;
}

int fseek(FILE* f, long off, int whence) {
    fflush(f);
    if (whence == SEEK_CUR) off -= (long)(f->rlen - f->rpos);
    f->rpos = f->rlen = 0;
    f->ungot = -1;
    f->eof = 0;
    return lseek(f->fd, off, whence) < 0 ? -1 : 0;
}

long ftell(FILE* f) {
    off_t p = lseek(f->fd, 0, SEEK_CUR);
    if (p < 0) return -1;
    return (long)(p - (off_t)(f->rlen - f->rpos) + (off_t)f->wpos - (f->ungot >= 0));
}
void rewind(FILE* f) { fseek(f, 0, SEEK_SET); f->err = 0; }
int feof(FILE* f) { return f->eof; }
int ferror(FILE* f) { return f->err; }
void clearerr(FILE* f) { f->eof = f->err = 0; }
int fileno(FILE* f) { return f->fd; }

void perror(const char* s) {
    if (s && *s) fprintf(stderr, "%s: %s\n", s, strerror(errno));
    else fprintf(stderr, "%s\n", strerror(errno));
}

/* ---- printf family */
typedef struct { FILE* f; unsigned char buf[256]; size_t n; } fsink;
static void fsink_out(char c, void* ctx) {
    fsink* s = (fsink*)ctx;
    s->buf[s->n++] = (unsigned char)c;
    if (s->n == sizeof s->buf) { put_locked(s->f, s->buf, s->n); s->n = 0; }
}

int vfprintf(FILE* f, const char* fmt, va_list ap) {
    fsink s;
    s.f = f;
    s.n = 0;
    __mos_lock_acquire(&f->lock);
    int n = mos_vformat(fsink_out, &s, fmt, ap);
    if (s.n) put_locked(f, s.buf, s.n);
    __mos_lock_release(&f->lock);
    return n;
}

int fprintf(FILE* f, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(f, fmt, ap);
    va_end(ap);
    return n;
}
int vprintf(const char* fmt, va_list ap) { return vfprintf(stdout, fmt, ap); }
int printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(stdout, fmt, ap);
    va_end(ap);
    return n;
}
int vsnprintf(char* b, size_t n, const char* fmt, va_list ap) { return mos_vsnprintf(b, n, fmt, ap); }
int vsprintf(char* b, const char* fmt, va_list ap) { return mos_vsnprintf(b, (size_t)-1 >> 1, fmt, ap); }
int snprintf(char* b, size_t n, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = mos_vsnprintf(b, n, fmt, ap);
    va_end(ap);
    return r;
}
int sprintf(char* b, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsprintf(b, fmt, ap);
    va_end(ap);
    return r;
}
int dprintf(int fd, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int r = mos_vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    write(fd, buf, (size_t)r < sizeof buf ? (size_t)r : sizeof buf - 1);
    return r;
}

/* ---- scanf family (subset: %d %i %u %x %o %c %s %[set] %f %e %g %n %%, with l/ll/h modifiers and
 * width). One engine reads from a string or a stream through peek/advance with one character of
 * lookahead, which goes back to the stream (ungetc) at the end. */
typedef struct {
    const char* s; /* string source, or 0 */
    FILE* f;       /* stream source (its lock held) */
    int la;        /* stream lookahead; -2 none */
    int pos;       /* characters consumed, for %n */
} scan_src;

static int sc_peek(scan_src* in) {
    if (in->s) return *in->s ? (unsigned char)*in->s : EOF;
    if (in->la == -2) in->la = getc_locked(in->f);
    return in->la;
}
static void sc_adv(scan_src* in) {
    in->pos++;
    if (in->s) in->s++;
    else in->la = -2;
}
/* appends the next character to tmp[*n] when it passes ok and there is room */
static int sc_take(scan_src* in, char* tmp, int* n, int maxw, int ok) {
    if (!ok || *n >= maxw) return 0;
    tmp[(*n)++] = (char)sc_peek(in);
    sc_adv(in);
    return 1;
}

static int digit_ok(int c, int base) {
    if (base == 8) return c >= '0' && c <= '7';
    if (base == 16) return isxdigit(c);
    return isdigit(c);
}

static int vscan(scan_src* in, const char* fmt, va_list ap) {
    int count = 0;
    while (*fmt) {
        if (isspace((unsigned char)*fmt)) {
            while (isspace(sc_peek(in))) sc_adv(in);
            fmt++;
            continue;
        }
        if (*fmt != '%' || fmt[1] == '%') {
            if (*fmt == '%') fmt++;
            if (sc_peek(in) != (unsigned char)*fmt) return count ? count : (sc_peek(in) == EOF ? EOF : 0);
            sc_adv(in);
            fmt++;
            continue;
        }
        fmt++;
        int suppress = 0, width = 0, lng = 0;
        if (*fmt == '*') { suppress = 1; fmt++; }
        while (isdigit((unsigned char)*fmt)) width = width * 10 + (*fmt++ - '0');
        while (*fmt == 'l' || *fmt == 'h' || *fmt == 'z' || *fmt == 'j' || *fmt == 't' || *fmt == 'L') {
            if (*fmt == 'h') lng--; else lng++;
            fmt++;
        }
        char c = *fmt++;
        if (c != 'c' && c != '[' && c != 'n') while (isspace(sc_peek(in))) sc_adv(in);
        if (sc_peek(in) == EOF && c != 'n') return count ? count : EOF;
        char tmp[64];
        int n = 0;
        int maxw = width && width < 63 ? width : 63; /* tmp holds 63 characters */
        switch (c) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
            int base = c == 'x' || c == 'X' || c == 'p' ? 16 : c == 'o' ? 8 : c == 'i' ? 0 : 10;
            sc_take(in, tmp, &n, maxw, sc_peek(in) == '-' || sc_peek(in) == '+');
            if ((base == 0 || base == 16) && sc_take(in, tmp, &n, maxw, sc_peek(in) == '0')) {
                if (sc_take(in, tmp, &n, maxw, sc_peek(in) == 'x' || sc_peek(in) == 'X')) base = 16;
                else if (base == 0) base = 8;
            }
            if (!base) base = 10;
            while (sc_take(in, tmp, &n, maxw, digit_ok(sc_peek(in), base))) {}
            tmp[n] = 0;
            char* end;
            long long v = (c == 'u' || c == 'p') ? (long long)strtoull(tmp, &end, base) : strtoll(tmp, &end, base);
            if (end == tmp) return count;
            if (!suppress) {
                if (c == 'p') *va_arg(ap, void**) = (void*)(unsigned long)v;
                else if (lng >= 1) *va_arg(ap, long*) = (long)v;
                else if (lng == -1) *va_arg(ap, short*) = (short)v;
                else if (lng <= -2) *va_arg(ap, char*) = (char)v;
                else *va_arg(ap, int*) = (int)v;
                count++;
            }
            break;
        }
        case 'f': case 'e': case 'g': case 'E': case 'G': case 'a': {
            sc_take(in, tmp, &n, maxw, sc_peek(in) == '-' || sc_peek(in) == '+');
            int alpha = isalpha(sc_peek(in)); /* inf, infinity, nan */
            if (alpha) {
                while (sc_take(in, tmp, &n, maxw, isalpha(sc_peek(in)))) {}
            } else {
                while (sc_take(in, tmp, &n, maxw, isdigit(sc_peek(in)))) {}
                if (sc_take(in, tmp, &n, maxw, sc_peek(in) == '.'))
                    while (sc_take(in, tmp, &n, maxw, isdigit(sc_peek(in)))) {}
                if (n && sc_take(in, tmp, &n, maxw, sc_peek(in) == 'e' || sc_peek(in) == 'E')) {
                    sc_take(in, tmp, &n, maxw, sc_peek(in) == '-' || sc_peek(in) == '+');
                    while (sc_take(in, tmp, &n, maxw, isdigit(sc_peek(in)))) {}
                }
            }
            tmp[n] = 0;
            char* end;
            double v = strtod(tmp, &end);
            if (end == tmp) return count;
            if (!suppress) {
                if (lng >= 1) *va_arg(ap, double*) = v;
                else *va_arg(ap, float*) = (float)v;
                count++;
            }
            break;
        }
        case 's': {
            char* out = suppress ? 0 : va_arg(ap, char*);
            int k = 0;
            for (int ch; (ch = sc_peek(in)) != EOF && !isspace(ch) && (!width || k < width); k++) {
                if (out) out[k] = (char)ch;
                sc_adv(in);
            }
            if (out) { out[k] = 0; count++; }
            break;
        }
        case 'c': {
            char* out = suppress ? 0 : va_arg(ap, char*);
            int k = width ? width : 1;
            for (int i = 0; i < k && sc_peek(in) != EOF; i++) {
                if (out) out[i] = (char)sc_peek(in);
                sc_adv(in);
            }
            if (out) count++;
            break;
        }
        case '[': {
            int neg = 0;
            if (*fmt == '^') { neg = 1; fmt++; }
            const char* set = fmt;
            if (*fmt == ']') fmt++;
            while (*fmt && *fmt != ']') fmt++;
            size_t setlen = (size_t)(fmt - set);
            if (*fmt) fmt++;
            char* out = suppress ? 0 : va_arg(ap, char*);
            int k = 0;
            for (int ch; (ch = sc_peek(in)) != EOF && (!width || k < width); k++) {
                int inset = memchr(set, ch, setlen) != 0;
                if (inset == neg) break;
                if (out) out[k] = (char)ch;
                sc_adv(in);
            }
            if (!k) return count;
            if (out) { out[k] = 0; count++; }
            break;
        }
        case 'n':
            if (!suppress) *va_arg(ap, int*) = in->pos;
            break;
        default:
            return count;
        }
    }
    return count;
}

void setbuf(FILE* f, char* buf) { setvbuf(f, buf, buf ? _IOFBF : _IONBF, BUFSIZ); }
int fgetpos(FILE* f, fpos_t* pos) {
    long p = ftell(f);
    if (p < 0) return -1;
    *pos = p;
    return 0;
}
int fsetpos(FILE* f, const fpos_t* pos) { return fseek(f, *pos, SEEK_SET); }
/* a file in /tmp that is unlinked at once, so it goes away when closed */
FILE* tmpfile(void) {
    char name[] = "/tmp/tmpfXXXXXX";
    int fd = mkstemp(name);
    if (fd < 0) return 0;
    unlink(name);
    FILE* f = fdopen(fd, "w+");
    if (!f) close(fd);
    return f;
}

int vsscanf(const char* s, const char* fmt, va_list ap) {
    scan_src in = {s, 0, -2, 0};
    return vscan(&in, fmt, ap);
}

int vfscanf(FILE* f, const char* fmt, va_list ap) {
    scan_src in = {0, f, -2, 0};
    __mos_lock_acquire(&f->lock);
    int r = vscan(&in, fmt, ap);
    if (in.la >= 0) { f->ungot = in.la; f->eof = 0; }
    __mos_lock_release(&f->lock);
    return r;
}

int vscanf(const char* fmt, va_list ap) { return vfscanf(stdin, fmt, ap); }

int fscanf(FILE* f, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vfscanf(f, fmt, ap);
    va_end(ap);
    return r;
}

int scanf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vfscanf(stdin, fmt, ap);
    va_end(ap);
    return r;
}

int sscanf(const char* s, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsscanf(s, fmt, ap);
    va_end(ap);
    return r;
}
