/* libdlplug.so: the shared object dltest loads. It uses the C library and a variable of the
 * program (both exported by the program, linked with -rdynamic), and libdlbase.so. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

extern int dlbase_add(int a, int b);
extern int dltest_host_value;               /* defined in dltest */
extern void dltest_note(const char* what);  /* defined in dltest */
extern int dltest_missing __attribute__((weak));

static const char* const words[] = {"zero", "one", "two"};  /* RELATIVE relocations */
size_t (*plug_strlen)(const char*) = strlen;                 /* a data reference to libc */
int plug_counter = 7;

__attribute__((constructor)) static void plug_init(void) { dltest_note("init"); }
__attribute__((destructor)) static void plug_fini(void) { dltest_note("fini"); }

int plug_sum(int a, int b) { return dlbase_add(a, b) + dltest_host_value; }

const char* plug_word(int i) { return i >= 0 && i < 3 ? words[i] : 0; }

char* plug_format(int n) {
    char* s = malloc(64);
    if (s) snprintf(s, 64, "plug %d %s %zu %d", n, plug_word(n % 3), plug_strlen("abcd"), &dltest_missing == 0);
    return s;
}
