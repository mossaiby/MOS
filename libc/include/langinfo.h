#ifndef _LANGINFO_H
#define _LANGINFO_H
#include <locale.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef int nl_item;
#define CODESET    0
#define RADIXCHAR  1
#define THOUSEP    2
#define D_T_FMT    3
#define D_FMT      4
#define T_FMT      5
#define YESEXPR    6
#define NOEXPR     7

char* nl_langinfo(nl_item item);

#ifdef __cplusplus
}
#endif
#endif
