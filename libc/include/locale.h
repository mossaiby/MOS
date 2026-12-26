#ifndef _LOCALE_H
#define _LOCALE_H
/* Locales. MOS has one: "C" (also called "POSIX" and "C.UTF-8"), whose multibyte encoding
   is UTF-8. setlocale accepts those names, "" and any name ending in UTF-8 (all mean the
   same locale); other names fail. */
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

#define LC_CTYPE    0
#define LC_NUMERIC  1
#define LC_TIME     2
#define LC_COLLATE  3
#define LC_MONETARY 4
#define LC_MESSAGES 5
#define LC_ALL      6

#define LC_CTYPE_MASK    (1 << LC_CTYPE)
#define LC_NUMERIC_MASK  (1 << LC_NUMERIC)
#define LC_TIME_MASK     (1 << LC_TIME)
#define LC_COLLATE_MASK  (1 << LC_COLLATE)
#define LC_MONETARY_MASK (1 << LC_MONETARY)
#define LC_MESSAGES_MASK (1 << LC_MESSAGES)
#define LC_ALL_MASK      0x3F

struct lconv {
    char* decimal_point;
    char* thousands_sep;
    char* grouping;
    char* int_curr_symbol;
    char* currency_symbol;
    char* mon_decimal_point;
    char* mon_thousands_sep;
    char* mon_grouping;
    char* positive_sign;
    char* negative_sign;
    char int_frac_digits, frac_digits, p_cs_precedes, p_sep_by_space;
    char n_cs_precedes, n_sep_by_space, p_sign_posn, n_sign_posn;
    char int_p_cs_precedes, int_p_sep_by_space, int_n_cs_precedes, int_n_sep_by_space;
    char int_p_sign_posn, int_n_sign_posn;
};

typedef struct __locale* locale_t;
#define LC_GLOBAL_LOCALE ((locale_t)-1)

char* setlocale(int category, const char* name);
struct lconv* localeconv(void);
locale_t newlocale(int mask, const char* name, locale_t base);
locale_t duplocale(locale_t l);
void freelocale(locale_t l);
locale_t uselocale(locale_t l);

#ifdef __cplusplus
}
#endif
#endif
