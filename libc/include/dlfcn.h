#ifndef _DLFCN_H
#define _DLFCN_H
/* Loading shared objects (.so) at run time: see dlopen(3). The program supplies the C library to
   the objects it loads, so it must be linked with -rdynamic (moscc -rdynamic). */
#ifdef __cplusplus
extern "C" {
#endif

#define RTLD_LAZY     0x0001   /* MOS always binds every symbol at load time */
#define RTLD_NOW      0x0002
#define RTLD_NOLOAD   0x0004   /* only return an object that is loaded already */
#define RTLD_LOCAL    0x0000
#define RTLD_GLOBAL   0x0100   /* its symbols serve objects loaded later */
#define RTLD_NODELETE 0x1000   /* dlclose never unloads it */
#define RTLD_DEFAULT  ((void*)0)

typedef struct {
    const char* dli_fname;     /* the object's path ("" for the program) */
    void* dli_fbase;           /* where it is loaded */
    const char* dli_sname;     /* the nearest symbol at or below the address, or 0 */
    void* dli_saddr;
} Dl_info;

void* dlopen(const char* file, int mode);
void* dlsym(void* handle, const char* name);
int dlclose(void* handle);
char* dlerror(void);
int dladdr(const void* addr, Dl_info* info);

#ifdef __cplusplus
}
#endif
#endif
