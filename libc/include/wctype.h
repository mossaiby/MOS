#ifndef _WCTYPE_H
#define _WCTYPE_H
/* Classification and case mapping of wide characters: ASCII, Latin-1, Latin Extended-A,
   Greek and Cyrillic have case; other letters count as alphabetic without case. */
#include <wchar.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef int wctype_t;
typedef int wctrans_t;

int iswalnum(wint_t c);
int iswalpha(wint_t c);
int iswblank(wint_t c);
int iswcntrl(wint_t c);
int iswdigit(wint_t c);
int iswgraph(wint_t c);
int iswlower(wint_t c);
int iswprint(wint_t c);
int iswpunct(wint_t c);
int iswspace(wint_t c);
int iswupper(wint_t c);
int iswxdigit(wint_t c);
wint_t towlower(wint_t c);
wint_t towupper(wint_t c);
wctype_t wctype(const char* name);
int iswctype(wint_t c, wctype_t t);
wctrans_t wctrans(const char* name);
wint_t towctrans(wint_t c, wctrans_t t);

#ifdef __cplusplus
}
#endif
#endif
