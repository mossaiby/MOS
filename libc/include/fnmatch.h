#ifndef _FNMATCH_H
#define _FNMATCH_H
#ifdef __cplusplus
extern "C" {
#endif
#define FNM_NOMATCH  1
#define FNM_NOESCAPE 0x01 /* backslash is an ordinary character */
#define FNM_PATHNAME 0x02 /* a slash is matched only by a slash */
#define FNM_PERIOD   0x04 /* a leading period is matched only by a period */
#define FNM_CASEFOLD 0x10 /* ignore case */
int fnmatch(const char* pattern, const char* string, int flags);
#ifdef __cplusplus
}
#endif
#endif
