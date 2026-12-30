#ifndef _ICONV_H
#define _ICONV_H
/* Character set conversion between UTF-8, ASCII, ISO-8859-1 (Latin-1), UTF-16 and UTF-32 (with
   LE/BE variants, UCS-2, UCS-4 and WCHAR_T). A "//TRANSLIT" target writes '?' for characters it
   cannot hold, "//IGNORE" leaves them out; either way iconv counts them in its return value. */
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef void* iconv_t;
iconv_t iconv_open(const char* tocode, const char* fromcode);
size_t iconv(iconv_t cd, char** inbuf, size_t* inleft, char** outbuf, size_t* outleft);
int iconv_close(iconv_t cd);
#ifdef __cplusplus
}
#endif
#endif
