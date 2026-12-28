/* Dates and time zones: gmtime, localtime, mktime, timegm, tzset and strftime.
 *
 * The real-time clock keeps UTC. The local zone comes from TZ, else from the first line of
 * /etc/timezone, else it is UTC. A zone is a name of a TZif file under /usr/share/zoneinfo
 * (or an absolute path), else a POSIX TZ string such as "CET-1CEST,M3.5.0,M10.5.0/3".
 * TZif files of version 1 to 4 are read; times past the last transition follow the file's
 * POSIX footer. A leading ':' is ignored. A name that is neither is UTC under that name. */
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <mos/mos.h>

static char g_tzn[2][16] = {"UTC", "UTC"};
char* tzname[2] = {g_tzn[0], g_tzn[1]};
long timezone;
int daylight;

#define TZ_MAXTYPES 256
#define TZ_MAXCHARS 256
#define TZ_MAXFILE (512 * 1024)

typedef struct {
    int kind; /* 'J' (1-365, no Feb 29), 'D' (0-365) or 'M' (month, week, day) */
    int n, m, w, d;
    long secs; /* local time of day of the change */
} Rule;
typedef struct {
    long std_off, dst_off; /* seconds east of UTC */
    char std_name[16], dst_name[16];
    int has_dst;
    Rule start, end;
} Posix;
typedef struct { long off; int isdst; int abbr; } Type;

static struct {
    char key[260]; /* what the zone was loaded from: "e" + TZ, or "f" + /etc/timezone */
    int loaded;
    int64_t* trans;
    unsigned char* tidx;
    int ntrans, ntypes;
    Type type[TZ_MAXTYPES];
    char abbrs[TZ_MAXCHARS];
    int has_posix;
    Posix px;
    char utc_name[16];
} Z;
static volatile int z_lock;
static int g_file_read; /* /etc/timezone has been read (tzset reads it again) */
static char g_file_zone[256];

static void zlock(void) {
    while (__atomic_test_and_set(&z_lock, __ATOMIC_ACQUIRE)) mos_yield();
}
static void zunlock(void) { __atomic_clear(&z_lock, __ATOMIC_RELEASE); }

/* ---- civil dates */
static long days_from_civil(long y, long mo, long d) { /* mo 0..11 */
    long yy = mo < 2 ? y - 1 : y, era = (yy >= 0 ? yy : yy - 399) / 400, yoe = yy - era * 400;
    long mp = mo < 2 ? mo + 10 : mo - 2, doy = (153 * mp + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}
static int is_leap(long y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

struct tm* gmtime_r(const time_t* t, struct tm* tm) {
    long v = (long)*t, days = v / 86400, rem = v % 86400;
    if (rem < 0) { rem += 86400; days--; }
    memset(tm, 0, sizeof *tm);
    tm->tm_sec = (int)(rem % 60);
    tm->tm_min = (int)(rem / 60 % 60);
    tm->tm_hour = (int)(rem / 3600);
    tm->tm_wday = (int)(((days + 4) % 7 + 7) % 7);
    long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    long doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    long m = mp < 10 ? mp + 3 : mp - 9, y = yoe + era * 400 + (m <= 2);
    tm->tm_mday = (int)(doy - (153 * mp + 2) / 5 + 1);
    tm->tm_mon = (int)m - 1;
    tm->tm_year = (int)(y - 1900);
    tm->tm_yday = (int)(days - days_from_civil(y, 0, 1));
    return tm;
}
struct tm* gmtime(const time_t* t) {
    static struct tm tm;
    return gmtime_r(t, &tm);
}

/* tm as UTC, out-of-range fields normalised; tm_wday and tm_yday are filled in */
time_t timegm(struct tm* tm) {
    long y = tm->tm_year + 1900L, mo = tm->tm_mon;
    y += mo / 12;
    mo %= 12;
    if (mo < 0) { mo += 12; y--; }
    long days = days_from_civil(y, mo, tm->tm_mday);
    time_t t = (time_t)(days * 86400L + tm->tm_hour * 3600L + tm->tm_min * 60L + tm->tm_sec);
    gmtime_r(&t, tm);
    return t;
}

/* ---- POSIX TZ strings */
static const char* p_name(const char* s, char* out) {
    int n = 0;
    if (*s == '<') {
        for (s++; *s && *s != '>'; s++)
            if (n < 15) out[n++] = *s;
        if (*s != '>') return 0;
        s++;
    } else {
        for (; (*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z'); s++)
            if (n < 15) out[n++] = *s;
    }
    out[n] = 0;
    return n >= 3 ? s : 0;
}
static const char* p_num(const char* s, long* v, long max) {
    if (*s < '0' || *s > '9') return 0;
    long x = 0;
    while (*s >= '0' && *s <= '9') {
        x = x * 10 + (*s++ - '0');
        if (x > max) return 0;
    }
    *v = x;
    return s;
}
/* [+-]hh[:mm[:ss]], hours up to 167 (TZif version 3) */
static const char* p_time(const char* s, long* out) {
    long sign = 1, h, m = 0, sec = 0;
    if (*s == '+') s++;
    else if (*s == '-') { sign = -1; s++; }
    if (!(s = p_num(s, &h, 167))) return 0;
    if (*s == ':') {
        if (!(s = p_num(s + 1, &m, 59))) return 0;
        if (*s == ':' && !(s = p_num(s + 1, &sec, 59))) return 0;
    }
    *out = sign * (h * 3600 + m * 60 + sec);
    return s;
}
static const char* p_rule(const char* s, Rule* r) {
    long a, b, c;
    if (*s == 'J') {
        if (!(s = p_num(s + 1, &a, 365)) || a < 1) return 0;
        r->kind = 'J', r->n = (int)a;
    } else if (*s == 'M') {
        if (!(s = p_num(s + 1, &a, 12)) || a < 1 || *s != '.') return 0;
        if (!(s = p_num(s + 1, &b, 5)) || b < 1 || *s != '.') return 0;
        if (!(s = p_num(s + 1, &c, 6))) return 0;
        r->kind = 'M', r->m = (int)a, r->w = (int)b, r->d = (int)c;
    } else {
        if (!(s = p_num(s, &a, 365))) return 0;
        r->kind = 'D', r->n = (int)a;
    }
    r->secs = 7200;
    if (*s == '/' && !(s = p_time(s + 1, &r->secs))) return 0;
    return s;
}
static int parse_posix(const char* s, Posix* p) {
    long off;
    memset(p, 0, sizeof *p);
    if (!(s = p_name(s, p->std_name)) || !(s = p_time(s, &off))) return -1;
    p->std_off = -off;
    if (!*s) return 0;
    if (!(s = p_name(s, p->dst_name))) return -1;
    p->has_dst = 1;
    p->dst_off = p->std_off + 3600;
    if (*s && *s != ',') {
        if (!(s = p_time(s, &off))) return -1;
        p->dst_off = -off;
    }
    if (!*s) { /* no rules: the United States' */
        p->start = (Rule){'M', 0, 3, 2, 0, 7200};
        p->end = (Rule){'M', 0, 11, 1, 0, 7200};
        return 0;
    }
    if (*s != ',' || !(s = p_rule(s + 1, &p->start)) || *s != ',' || !(s = p_rule(s + 1, &p->end)) || *s)
        return -1;
    return 0;
}
/* the day (since the epoch) on which rule r falls in year y */
static long rule_day(long y, const Rule* r) {
    long jan1 = days_from_civil(y, 0, 1);
    if (r->kind == 'J') return jan1 + r->n - 1 + (is_leap(y) && r->n >= 60);
    if (r->kind == 'D') return jan1 + r->n;
    long first = days_from_civil(y, r->m - 1, 1);
    long next = r->m == 12 ? days_from_civil(y + 1, 0, 1) : days_from_civil(y, r->m, 1);
    int wd = (int)(((first + 4) % 7 + 7) % 7);
    long d = first + (r->d - wd + 7) % 7 + (r->w - 1) * 7L;
    while (d >= next) d -= 7;
    return d;
}
static void posix_at(const Posix* p, long t, long* off, int* isdst, const char** name) {
    int dst = 0;
    if (p->has_dst) {
        struct tm tm;
        time_t lt = (time_t)(t + p->std_off);
        gmtime_r(&lt, &tm);
        long y = tm.tm_year + 1900L;
        long s = rule_day(y, &p->start) * 86400 + p->start.secs - p->std_off;
        long e = rule_day(y, &p->end) * 86400 + p->end.secs - p->dst_off;
        dst = s < e ? (t >= s && t < e) : !(t >= e && t < s);
    }
    *off = dst ? p->dst_off : p->std_off;
    *isdst = dst;
    *name = dst ? p->dst_name : p->std_name;
}

/* ---- TZif files */
static uint32_t be32(const unsigned char* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static int load_tzif(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    unsigned char* buf = malloc(TZ_MAXFILE);
    long n = 0, r;
    if (buf)
        while (n < TZ_MAXFILE && (r = read(fd, buf + n, TZ_MAXFILE - n)) > 0) n += r;
    close(fd);
    if (!buf) return -1;
    const unsigned char* h = buf;
    int tsz = 4, ret = -1;
    if (n < 44 || memcmp(buf, "TZif", 4)) goto out;
    uint32_t c[6]; /* isut, isstd, leap, time, type, char */
    for (int i = 0; i < 6; i++) c[i] = be32(buf + 20 + 4 * i);
    if (buf[4] >= '2') { /* skip the 32-bit data to the 64-bit header */
        unsigned long v1 = 44 + c[3] * 5UL + c[4] * 6UL + c[5] + c[2] * 8UL + c[1] + c[0];
        if (v1 + 44 > (unsigned long)n || memcmp(buf + v1, "TZif", 4)) goto out;
        h = buf + v1;
        tsz = 8;
        for (int i = 0; i < 6; i++) c[i] = be32(h + 20 + 4 * i);
    }
    if (c[4] == 0 || c[4] > TZ_MAXTYPES || c[5] > TZ_MAXCHARS || c[3] > 100000) goto out;
    const unsigned char* d = h + 44;
    unsigned long need = c[3] * (unsigned long)tsz + c[3] + c[4] * 6UL + c[5] + c[2] * (tsz + 4UL) + c[1] + c[0];
    if ((unsigned long)(d - buf) + need > (unsigned long)n) goto out;
    Z.trans = malloc(c[3] * sizeof *Z.trans + 1);
    Z.tidx = malloc(c[3] + 1);
    if (!Z.trans || !Z.tidx) goto out;
    for (uint32_t i = 0; i < c[3]; i++, d += tsz)
        Z.trans[i] = tsz == 8 ? (int64_t)((uint64_t)be32(d) << 32 | be32(d + 4)) : (int64_t)(int32_t)be32(d);
    for (uint32_t i = 0; i < c[3]; i++) {
        Z.tidx[i] = *d++;
        if (Z.tidx[i] >= c[4]) goto out;
    }
    for (uint32_t i = 0; i < c[4]; i++, d += 6) {
        Z.type[i].off = (int32_t)be32(d);
        Z.type[i].isdst = d[4] != 0;
        Z.type[i].abbr = d[5] < c[5] ? d[5] : -1;
    }
    memcpy(Z.abbrs, d, c[5]);
    Z.abbrs[TZ_MAXCHARS - 1] = 0;
    if (c[5]) Z.abbrs[c[5] - 1] = 0;
    d += c[5] + c[2] * (tsz + 4UL) + c[1] + c[0];
    Z.ntrans = (int)c[3];
    Z.ntypes = (int)c[4];
    if (tsz == 8 && d < buf + n && *d == '\n') { /* the footer: a POSIX TZ string */
        char foot[128];
        int k = 0;
        for (d++; d < buf + n && *d != '\n' && k < (int)sizeof foot - 1; d++) foot[k++] = (char)*d;
        foot[k] = 0;
        if (k && parse_posix(foot, &Z.px) == 0) Z.has_posix = 1;
    }
    ret = 0;
out:
    free(buf);
    return ret;
}

/* ---- the zone in use; z_lock held */
static const char* type_name(int i) { return Z.type[i].abbr >= 0 ? Z.abbrs + Z.type[i].abbr : ""; }
static void zone_at(long t, long* off, int* isdst, const char** name) {
    if (Z.ntypes) {
        int i = -1;
        if (Z.ntrans && t >= Z.trans[0]) {
            if (t >= Z.trans[Z.ntrans - 1] && Z.has_posix) {
                posix_at(&Z.px, t, off, isdst, name);
                return;
            }
            int lo = 0, hi = Z.ntrans - 1; /* the last transition at or before t */
            while (lo < hi) {
                int mid = (lo + hi + 1) / 2;
                if (Z.trans[mid] <= t) lo = mid;
                else hi = mid - 1;
            }
            i = Z.tidx[lo];
        } else if (!Z.ntrans && Z.has_posix) {
            posix_at(&Z.px, t, off, isdst, name);
            return;
        } else { /* before the first transition: the first standard-time type */
            for (i = 0; i < Z.ntypes && Z.type[i].isdst; i++)
                ;
            if (i == Z.ntypes) i = 0;
        }
        *off = Z.type[i].off;
        *isdst = Z.type[i].isdst;
        *name = type_name(i);
        return;
    }
    if (Z.has_posix) {
        posix_at(&Z.px, t, off, isdst, name);
        return;
    }
    *off = 0;
    *isdst = 0;
    *name = Z.utc_name;
}
static void set_names(void) {
    const char *sn = Z.utc_name, *dn = 0;
    long soff = 0;
    int dst = 0;
    if (Z.has_posix) {
        sn = Z.px.std_name, soff = Z.px.std_off;
        if (Z.px.has_dst) dn = Z.px.dst_name, dst = 1;
    } else if (Z.ntypes) { /* the types in use last */
        int si = -1, di = -1;
        for (int i = 0; i < Z.ntrans; i++) {
            if (Z.type[Z.tidx[i]].isdst) di = Z.tidx[i];
            else si = Z.tidx[i];
        }
        if (si < 0) si = 0;
        sn = type_name(si), soff = Z.type[si].off;
        if (di >= 0) dn = type_name(di), dst = 1;
    }
    snprintf(g_tzn[0], sizeof g_tzn[0], "%s", sn);
    snprintf(g_tzn[1], sizeof g_tzn[1], "%s", dn ? dn : sn);
    timezone = -soff;
    daylight = dst;
}
static void zone_load(const char* key) {
    free(Z.trans);
    free(Z.tidx);
    memset(&Z, 0, sizeof Z);
    snprintf(Z.key, sizeof Z.key, "%s", key);
    Z.loaded = 1;
    strcpy(Z.utc_name, "UTC");
    const char* s = key + 1;
    if (*s == ':') s++;
    if (*s) {
        char path[300];
        int ok = -1;
        if (*s == '/') ok = load_tzif(s);
        else if (!strstr(s, "..")) {
            snprintf(path, sizeof path, "/usr/share/zoneinfo/%s", s);
            ok = load_tzif(path);
        }
        if (ok) {
            free(Z.trans);
            free(Z.tidx);
            Z.trans = 0, Z.tidx = 0, Z.ntrans = Z.ntypes = 0, Z.has_posix = 0;
            if (parse_posix(s, &Z.px) == 0) Z.has_posix = 1;
            else { /* unknown: UTC, under its name if it looks like one */
                int n = 0;
                while (n < 15 && ((s[n] >= 'A' && s[n] <= 'Z') || (s[n] >= 'a' && s[n] <= 'z'))) n++;
                if (n >= 3 && !s[n]) memcpy(Z.utc_name, s, n), Z.utc_name[n] = 0;
            }
        }
    }
    set_names();
}
static void read_zone_file(void) {
    g_file_zone[0] = 0;
    int fd = open("/etc/timezone", O_RDONLY);
    if (fd >= 0) {
        long n = read(fd, g_file_zone, sizeof g_file_zone - 1);
        close(fd);
        if (n < 0) n = 0;
        g_file_zone[n] = 0;
        char* p = g_file_zone;
        while (*p == ' ' || *p == '\t') p++;
        memmove(g_file_zone, p, strlen(p) + 1);
        p = g_file_zone + strcspn(g_file_zone, "\r\n");
        while (p > g_file_zone && (p[-1] == ' ' || p[-1] == '\t')) p--;
        *p = 0;
    }
    g_file_read = 1;
}
/* load the zone if TZ or /etc/timezone named another */
static void zone_update(int reread) {
    const char* e = getenv("TZ");
    char key[260];
    if (e) snprintf(key, sizeof key, "e%s", e);
    else {
        if (reread || !g_file_read) read_zone_file();
        snprintf(key, sizeof key, "f%s", g_file_zone);
    }
    if (!Z.loaded || strcmp(key, Z.key)) zone_load(key);
}

void tzset(void) {
    zlock();
    zone_update(1);
    zunlock();
}

struct tm* localtime_r(const time_t* t, struct tm* tm) {
    long off;
    int dst;
    const char* name;
    zlock();
    zone_update(0);
    zone_at((long)*t, &off, &dst, &name);
    zunlock();
    time_t lt = (time_t)((long)*t + off);
    gmtime_r(&lt, tm);
    tm->tm_isdst = dst;
    return tm;
}
struct tm* localtime(const time_t* t) {
    static struct tm tm;
    return localtime_r(t, &tm);
}

/* tm as local time. A time that falls twice (the hour when the clocks go back) is taken as
 * the earlier one unless tm_isdst says otherwise; one that does not occur (when they go
 * forward) is moved on by the change. tm_isdst > 0 or == 0 takes the time as daylight or
 * standard time if the zone has that kind of time around then. */
time_t mktime(struct tm* tm) {
    struct tm c = *tm;
    long L = (long)timegm(&c), o[2], k;
    int dst[2], ok[2], want = tm->tm_isdst;
    const char* name;
    zlock();
    zone_update(0);
    zone_at(L - 2 * 86400L, &o[0], &dst[0], &name);
    zone_at(L + 2 * 86400L, &o[1], &dst[1], &name);
    for (int i = 0; i < 2; i++) {
        int d;
        zone_at(L - o[i], &k, &d, &name);
        ok[i] = k == o[i];
    }
    int pick = ok[0] ? 0 : ok[1] ? 1 : 0;
    if (ok[0] && ok[1] && o[0] != o[1] && want >= 0 && dst[0] != (want > 0) && dst[1] == (want > 0)) pick = 1;
    long t = L - o[pick];
    if (want >= 0) {
        int d;
        zone_at(t, &k, &d, &name);
        if (d != (want > 0))
            for (int i = 0; i < 2; i++)
                if (dst[i] == (want > 0)) { t = L - o[i]; break; }
    }
    zunlock();
    time_t r = (time_t)t;
    localtime_r(&r, tm);
    return r;
}

/* ---- strftime */
typedef struct { char* s; size_t max, o; int full; } Out;
static void put(Out* w, const char* p) {
    for (; *p; p++) {
        if (w->o + 1 >= w->max) { w->full = 1; return; }
        w->s[w->o++] = *p;
    }
}
static int iso_weeks(long y) {
    long p = (y + y / 4 - y / 100 + y / 400) % 7, q = ((y - 1) + (y - 1) / 4 - (y - 1) / 100 + (y - 1) / 400) % 7;
    return 52 + (p == 4 || q == 3);
}
static void iso_week(const struct tm* tm, long* year, int* week) {
    long y = tm->tm_year + 1900L;
    int wd = (tm->tm_wday + 6) % 7, w = (tm->tm_yday - wd + 10) / 7;
    if (w < 1) w = iso_weeks(--y);
    else if (w > iso_weeks(y)) w = 1, y++;
    *year = y;
    *week = w;
}
/* the offset and name of the zone at tm, a local time */
static void tm_zone(const struct tm* tm, long* off, char* name, size_t n) {
    struct tm c = *tm;
    long L = (long)timegm(&c);
    c = *tm;
    long t = (long)mktime(&c);
    int d;
    const char* nm;
    *off = L - t;
    zlock();
    zone_at(t, off, &d, &nm);
    snprintf(name, n, "%s", nm);
    zunlock();
}
static void fmt(Out* w, const char* f, const struct tm* tm) {
    static const char* const wd[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    static const char* const mn[] = {"January", "February", "March",     "April",   "May",      "June",
                                     "July",    "August",   "September", "October", "November", "December"};
    for (; *f && !w->full; f++) {
        if (*f != '%') {
            char ch[2] = {*f, 0};
            put(w, ch);
            continue;
        }
        f++;
        while (*f == 'E' || *f == 'O') f++;
        char t[64];
        int hr12 = tm->tm_hour % 12 ? tm->tm_hour % 12 : 12;
        long y;
        int wk;
        t[0] = 0;
        switch (*f) {
        case 0: return;
        case 'a': snprintf(t, sizeof t, "%.3s", wd[(unsigned)tm->tm_wday % 7]); break;
        case 'A': snprintf(t, sizeof t, "%s", wd[(unsigned)tm->tm_wday % 7]); break;
        case 'b': case 'h': snprintf(t, sizeof t, "%.3s", mn[(unsigned)tm->tm_mon % 12]); break;
        case 'B': snprintf(t, sizeof t, "%s", mn[(unsigned)tm->tm_mon % 12]); break;
        case 'c': fmt(w, "%a %b %e %H:%M:%S %Y", tm); break;
        case 'C': snprintf(t, sizeof t, "%02d", (tm->tm_year + 1900) / 100); break;
        case 'd': snprintf(t, sizeof t, "%02d", tm->tm_mday); break;
        case 'D': case 'x': fmt(w, "%m/%d/%y", tm); break;
        case 'e': snprintf(t, sizeof t, "%2d", tm->tm_mday); break;
        case 'F': fmt(w, "%Y-%m-%d", tm); break;
        case 'g': iso_week(tm, &y, &wk); snprintf(t, sizeof t, "%02ld", (y % 100 + 100) % 100); break;
        case 'G': iso_week(tm, &y, &wk); snprintf(t, sizeof t, "%ld", y); break;
        case 'H': snprintf(t, sizeof t, "%02d", tm->tm_hour); break;
        case 'I': snprintf(t, sizeof t, "%02d", hr12); break;
        case 'j': snprintf(t, sizeof t, "%03d", tm->tm_yday + 1); break;
        case 'k': snprintf(t, sizeof t, "%2d", tm->tm_hour); break;
        case 'l': snprintf(t, sizeof t, "%2d", hr12); break;
        case 'm': snprintf(t, sizeof t, "%02d", tm->tm_mon + 1); break;
        case 'M': snprintf(t, sizeof t, "%02d", tm->tm_min); break;
        case 'n': strcpy(t, "\n"); break;
        case 'p': strcpy(t, tm->tm_hour < 12 ? "AM" : "PM"); break;
        case 'P': strcpy(t, tm->tm_hour < 12 ? "am" : "pm"); break;
        case 'r': fmt(w, "%I:%M:%S %p", tm); break;
        case 'R': fmt(w, "%H:%M", tm); break;
        case 's': {
            struct tm c = *tm;
            snprintf(t, sizeof t, "%ld", (long)mktime(&c));
            break;
        }
        case 'S': snprintf(t, sizeof t, "%02d", tm->tm_sec); break;
        case 't': strcpy(t, "\t"); break;
        case 'T': case 'X': fmt(w, "%H:%M:%S", tm); break;
        case 'u': snprintf(t, sizeof t, "%d", tm->tm_wday ? tm->tm_wday : 7); break;
        case 'U': snprintf(t, sizeof t, "%02d", (tm->tm_yday + 7 - tm->tm_wday) / 7); break;
        case 'V': iso_week(tm, &y, &wk); snprintf(t, sizeof t, "%02d", wk); break;
        case 'w': snprintf(t, sizeof t, "%d", tm->tm_wday); break;
        case 'W': snprintf(t, sizeof t, "%02d", (tm->tm_yday + 7 - (tm->tm_wday + 6) % 7) / 7); break;
        case 'y': snprintf(t, sizeof t, "%02d", ((tm->tm_year + 1900) % 100 + 100) % 100); break;
        case 'Y': snprintf(t, sizeof t, "%d", tm->tm_year + 1900); break;
        case 'z': case 'Z': {
            long off;
            char name[16];
            tm_zone(tm, &off, name, sizeof name);
            if (*f == 'Z') snprintf(t, sizeof t, "%s", name);
            else {
                long a = off < 0 ? -off : off;
                snprintf(t, sizeof t, "%c%02ld%02ld", off < 0 ? '-' : '+', a / 3600, a / 60 % 60);
            }
            break;
        }
        case '%': strcpy(t, "%"); break;
        default: snprintf(t, sizeof t, "%%%c", *f); break;
        }
        put(w, t);
    }
}
/* the length written, or 0 if it (with its terminating 0) did not fit in max bytes */
size_t strftime(char* s, size_t max, const char* f, const struct tm* tm) {
    Out w = {s, max, 0, 0};
    if (!max) return 0;
    fmt(&w, f, tm);
    s[w.o] = 0;
    return w.full ? 0 : w.o;
}
