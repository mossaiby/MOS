/* Helpers shared by the MOS UEFI loaders (boot/uefi/<arch>/loader.c): console output, memory
 * and GUID helpers, BOOT.CFG parsing primitives and whole-file reads from the boot volume.
 * Included once by each loader; everything is static. */
#ifndef MOS_EFILIB_H
#define MOS_EFILIB_H
#include "efi.h"

#define EFILIB __attribute__((unused))

EFILIB static EFI_SYSTEM_TABLE* ST;
EFILIB static EFI_BOOT_SERVICES* BS;

static const EFI_GUID LOADED_IMAGE_GUID = {0x5B1B31A1, 0x9562, 0x11d2, {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID SIMPLE_FS_GUID = {0x964E5B22, 0x6459, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID FILE_INFO_GUID = {0x09576E92, 0x6D3F, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};

/* ---------------------------------------------------------------- small helpers */
EFILIB static void* mem_copy(void* d, const void* s, size_t n) {
    uint8_t* dd = (uint8_t*)d;
    const uint8_t* ss = (const uint8_t*)s;
    while (n--) *dd++ = *ss++;
    return d;
}
EFILIB static void* mem_set(void* d, int v, size_t n) {
    uint8_t* dd = (uint8_t*)d;
    while (n--) *dd++ = (uint8_t)v;
    return d;
}
/* the compiler may emit calls to these */
void* memcpy(void* d, const void* s, size_t n) { return mem_copy(d, s, n); }
void* memset(void* d, int v, size_t n) { return mem_set(d, v, n); }

EFILIB static int guid_eq(const EFI_GUID* a, const EFI_GUID* b) {
    const uint8_t *x = (const uint8_t*)a, *y = (const uint8_t*)b;
    for (int i = 0; i < 16; i++) if (x[i] != y[i]) return 0;
    return 1;
}

EFILIB static void print(const char* s) {
    CHAR16 buf[128];
    while (*s) {
        int n = 0;
        while (*s && n < 126) {
            if (*s == '\n') buf[n++] = '\r';
            buf[n++] = (CHAR16)(unsigned char)*s++;
        }
        buf[n] = 0;
        ST->ConOut->OutputString(ST->ConOut, buf);
    }
}

EFILIB static void print_hex(uint64_t v) {
    char b[19] = "0x";
    for (int i = 0; i < 16; i++) b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
    b[18] = 0;
    print(b);
}

EFILIB static void print_dec(uint64_t v) {
    char b[24];
    int i = 23;
    b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    print(b + i);
}

EFILIB static void fail(const char* what, EFI_STATUS st) {
    print("MOS uefi: error: ");
    print(what);
    print(" (status ");
    print_hex(st);
    print(")\n");
    for (;;) BS->Stall(1000000);
}

EFILIB static uint32_t parse_num(const char* s, int64_t n, int64_t* i) {
    uint32_t v = 0;
    while (*i < n && s[*i] >= '0' && s[*i] <= '9') v = v * 10 + (uint32_t)(s[(*i)++] - '0');
    return v;
}

EFILIB static int key_at(const char* s, int64_t n, int64_t i, const char* key) {
    int64_t k = 0;
    while (key[k]) {
        if (i + k >= n || s[i + k] != key[k]) return 0;
        k++;
    }
    return (int)k;
}

/* ---------------------------------------------------------------- files */
EFILIB static EFI_FILE_PROTOCOL* g_root;

/* Read a whole file; returns its size, or -1 if it does not exist. dest == 0: AllocatePool. */
EFILIB static int64_t read_file(const CHAR16* path, void** dest, uint64_t max) {
    EFI_FILE_PROTOCOL* f;
    if (g_root->Open(g_root, &f, path, EFI_FILE_MODE_READ, 0) != EFI_SUCCESS) return -1;
    uint8_t info_buf[256];
    UINTN isz = sizeof info_buf;
    EFI_STATUS st = f->GetInfo(f, &FILE_INFO_GUID, &isz, info_buf);
    if (EFI_ERROR(st)) fail("GetInfo", st);
    uint64_t size = ((EFI_FILE_INFO*)info_buf)->FileSize;
    if (max && size > max) fail("file too large", 0);
    if (!*dest) {
        st = BS->AllocatePool(EfiLoaderData, size + 1, dest);
        if (EFI_ERROR(st)) fail("AllocatePool", st);
    }
    UINTN n = size;
    st = f->Read(f, &n, *dest);
    if (EFI_ERROR(st) || n != size) fail("read", st);
    f->Close(f);
    return (int64_t)size;
}

#endif
