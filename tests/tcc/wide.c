/* Wide characters through tcc on MOS: count the characters and columns of a UTF-8 line,
 * upper-case it, and format it with swprintf. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <locale.h>

int main(void) {
    const char* line = "gr\xc3\xbc\xc3\x9f \xce\xb1\xce\xb2 \xe4\xb8\xad";   /* gruess alpha-beta zhong */
    setlocale(LC_ALL, "");
    wchar_t w[32];
    size_t n = mbstowcs(w, line, 32);
    for (size_t i = 0; i < n; i++) w[i] = (wchar_t)towupper((wint_t)w[i]);
    wchar_t out[64];
    swprintf(out, 64, L"[%ls] %d chars %d columns", w, (int)n, wcswidth(w, n));
    char back[128];
    wcstombs(back, out, sizeof back);
    printf("%s %s\n", back, MB_CUR_MAX == 4 ? "utf-8" : "?");
    return 0;
}
