#ifndef _TIME_H
#define _TIME_H
#include <sys/types.h>
#define CLOCKS_PER_SEC 1000L
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
struct timespec {
    time_t tv_sec;
    long tv_nsec;
};
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};
#ifdef __cplusplus
extern "C" {
#endif
clock_t clock(void);
time_t time(time_t* t);
int clock_gettime(int clk, struct timespec* ts);
int nanosleep(const struct timespec* req, struct timespec* rem);
struct tm* gmtime(const time_t* t);
struct tm* localtime(const time_t* t);
time_t mktime(struct tm* tm);
time_t timegm(struct tm* tm);
double difftime(time_t a, time_t b);
char* asctime(const struct tm* tm);
char* ctime(const time_t* t);
size_t strftime(char* s, size_t max, const char* fmt, const struct tm* tm);
#ifdef __cplusplus
}
#endif
#endif
