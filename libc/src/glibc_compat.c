/* ABI shims for prebuilt toolchain archives (GCC's libsupc++ / libgcc_eh are built
 * against glibc). Only what those archives reference is provided here. */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>
#include <stdint.h>
#include "libc_internal.h"

char* secure_getenv(const char* name) { return getenv(name); }
unsigned long __isoc23_strtoul(const char* s, char** end, int base) { return strtoul(s, end, base); }
long __isoc23_strtol(const char* s, char** end, int base) { return strtol(s, end, base); }

int __sprintf_chk(char* buf, int flag, size_t len, const char* fmt, ...) {
    (void)flag;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, len, fmt, ap);
    va_end(ap);
    return r;
}

void __stack_chk_fail(void) {
    static const char msg[] = "*** stack smashing detected ***\n";
    write(2, msg, sizeof msg - 1);
    _exit(134);
}

/* glibc 2.35 _dl_find_object: lets the libgcc unwinder locate .eh_frame_hdr.
 * MOS programs are single static images, so every PC maps to the main program. */
struct dl_find_object {
    unsigned long long dlfo_flags;
    void* dlfo_map_start;
    void* dlfo_map_end;
    void* dlfo_link_map;
    void* dlfo_eh_frame;
    unsigned long long reserved[7];
};

extern uintptr_t __mos_image_start, __mos_image_end, __mos_eh_frame_hdr;

int _dl_find_object(void* pc, struct dl_find_object* out) {
    uintptr_t p = (uintptr_t)pc;
    if (!__mos_eh_frame_hdr || p < __mos_image_start || p >= __mos_image_end) return -1;
    out->dlfo_flags = 0;
    out->dlfo_map_start = (void*)__mos_image_start;
    out->dlfo_map_end = (void*)__mos_image_end;
    out->dlfo_link_map = 0;
    out->dlfo_eh_frame = (void*)__mos_eh_frame_hdr;
    return 0;
}

/* dl_iterate_phdr (<link.h>): one object, the program itself (libgcc's unwinder finds
 * PT_GNU_EH_FRAME through it). */
#include <link.h>
extern const void* __mos_phdr;
extern uintptr_t __mos_phnum, __mos_load_bias;

int dl_iterate_phdr(int (*callback)(struct dl_phdr_info*, size_t, void*), void* data) {
    struct dl_phdr_info info = {0};
    if (!__mos_phdr) return 0;
    info.dlpi_addr = __mos_load_bias;
    info.dlpi_name = "";
    info.dlpi_phdr = (const ElfW(Phdr)*)__mos_phdr;
    info.dlpi_phnum = (ElfW(Half))__mos_phnum;
    info.dlpi_adds = 1;
    return callback(&info, sizeof info, data);
}

/* AArch64 GCC code keeps the stack-protector canary in a global (x86_64 uses the TCB);
 * start.c sets it per process. */
uintptr_t __stack_chk_guard = (uintptr_t)0x5e4d6f53a9c3d217ull;

/* libgcc's AArch64 atomics probe the CPU features (AT_HWCAP); 0 selects the portable LL/SC code. */
unsigned long __getauxval(unsigned long type) { (void)type; return 0; }
unsigned long getauxval(unsigned long type) { (void)type; return 0; }
