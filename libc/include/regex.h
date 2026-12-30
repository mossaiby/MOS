#ifndef _REGEX_H
#define _REGEX_H
/* POSIX regular expressions, basic (BRE) and extended (ERE), with the GNU extensions \| \+ \?
   in BREs, back-references \1-\9 in both, and \w \W \s \S \b \B \< \>. Matching is on bytes
   (a bracket expression holds bytes, not UTF-8 characters) and finds the leftmost-longest
   match by backtracking; an expression that needs more than about 20 million steps on one
   string gives up and reports the longest match found by then. */
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef int regoff_t;
typedef struct {
    size_t re_nsub;     /* parenthesized subexpressions */
    void* __impl;
} regex_t;
typedef struct { regoff_t rm_so, rm_eo; } regmatch_t;

#define REG_EXTENDED 1
#define REG_ICASE    2
#define REG_NEWLINE  4
#define REG_NOSUB    8
#define REG_NOTBOL   1
#define REG_NOTEOL   2

#define REG_NOMATCH  1
#define REG_BADPAT   2
#define REG_ECOLLATE 3
#define REG_ECTYPE   4
#define REG_EESCAPE  5
#define REG_ESUBREG  6
#define REG_EBRACK   7
#define REG_EPAREN   8
#define REG_EBRACE   9
#define REG_BADBR    10
#define REG_ERANGE   11
#define REG_ESPACE   12
#define REG_BADRPT   13

#ifndef RE_DUP_MAX
#define RE_DUP_MAX 255
#endif

int regcomp(regex_t* re, const char* pattern, int cflags);
int regexec(const regex_t* re, const char* s, size_t nmatch, regmatch_t pmatch[], int eflags);
size_t regerror(int err, const regex_t* re, char* buf, size_t size);
void regfree(regex_t* re);
#ifdef __cplusplus
}
#endif
#endif
