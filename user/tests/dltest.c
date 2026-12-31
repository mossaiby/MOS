/* dltest: loads /lib/libdlplug.so (which needs /lib/libdlbase.so) with dlopen and checks
 * dlsym, dladdr, dlerror, dl_iterate_phdr, constructors, destructors and dlclose. Linked with
 * -rdynamic, so the objects it loads get the C library and dltest_* from it. */
#include <dlfcn.h>
#include <link.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int dltest_host_value = 1000;
static char notes[64];
static int failures;

void dltest_note(const char* what) {
    strncat(notes, what, sizeof notes - strlen(notes) - 2);
    strcat(notes, " ");
}

#define CHECK(c)                                                \
    do {                                                        \
        if (!(c)) {                                             \
            printf("dltest: FAIL line %d: %s\n", __LINE__, #c); \
            failures++;                                         \
        }                                                       \
    } while (0)

static int count_objects(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size;
    int* n = data;
    if (strstr(info->dlpi_name, "libdl")) (*n)++;
    return 0;
}

int main(void) {
    CHECK(dlopen("libnonexistent.so", RTLD_NOW) == 0);
    const char* e = dlerror();
    CHECK(e && strstr(e, "libnonexistent.so"));
    CHECK(dlerror() == 0);

    void* h = dlopen("libdlplug.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        printf("dltest: FAIL dlopen: %s\n", dlerror());
        return 1;
    }
    CHECK(!strcmp(notes, "init "));
    int (*sum)(int, int) = (int (*)(int, int))dlsym(h, "plug_sum");
    const char* (*word)(int) = (const char* (*)(int))dlsym(h, "plug_word");
    char* (*format)(int) = (char* (*)(int))dlsym(h, "plug_format");
    int* counter = dlsym(h, "plug_counter");
    CHECK(sum && word && format && counter);
    if (sum) CHECK(sum(2, 3) == 1105); /* 2 + 3 + 100 (libdlbase's constructor) + 1000 */
    if (word) CHECK(!strcmp(word(2), "two"));
    if (format) {
        char* s = format(4);
        CHECK(s && !strcmp(s, "plug 4 one 4 1"));
        free(s);
    }
    if (counter) CHECK(*counter == 7);
    CHECK(dlsym(h, "dlbase_add") != 0);          /* found through the dependency */
    CHECK(dlsym(RTLD_DEFAULT, "plug_sum") == 0); /* RTLD_LOCAL: not in the global scope */
    CHECK(dlsym(RTLD_DEFAULT, "printf") == (void*)printf);
    CHECK(dlsym(h, "no_such_symbol") == 0 && dlerror() != 0);

    Dl_info info;
    CHECK(sum && dladdr((void*)sum, &info) && strstr(info.dli_fname, "/lib/libdlplug.so") && info.dli_sname &&
          !strcmp(info.dli_sname, "plug_sum"));
    CHECK(dladdr((void*)main, &info) && info.dli_sname && !strcmp(info.dli_sname, "main"));
    int n = 0;
    dl_iterate_phdr(count_objects, &n);
    CHECK(n == 2);

    void* again = dlopen("/lib/libdlplug.so", RTLD_NOW | RTLD_NOLOAD);
    CHECK(again == h);
    CHECK(dlclose(again) == 0 && !strstr(notes, "fini"));
    CHECK(dlclose(h) == 0 && !strcmp(notes, "init fini "));
    CHECK(dlopen("libdlplug.so", RTLD_NOW | RTLD_NOLOAD) == 0);
    n = 0;
    dl_iterate_phdr(count_objects, &n);
    CHECK(n == 0);

    void* self = dlopen(0, RTLD_NOW);
    CHECK(self && dlsym(self, "dltest_host_value") == &dltest_host_value);
    printf(failures ? "dltest: %d failures\n" : "dltest: ok\n", failures);
    return failures != 0;
}
