/* MOS UEFI loader (\EFI\BOOT\BOOTX64.EFI).
 *
 * Produces the same machine state and BootInfo as the BIOS loader (boot/stage2.asm), so the
 * kernel runs unchanged:
 *   1. read \MOS\KERNEL.BIN (flat image, 'MOSK' header) into physical 1 MiB, and the
 *      optional \EFI\MOS\BOOT.CFG ("flags=N");
 *   2. pick a 32-bit GOP mode (1024x768 preferred) for the framebuffer;
 *   3. place the 8x16 font, BootInfo (v2, with the ACPI RSDP from the configuration table),
 *      a GDT, the handoff stub and the page tables in low memory (below 1 MiB, which the
 *      kernel keeps reserved);
 *   4. convert the UEFI memory map into E820-style entries, ExitBootServices, and jump.
 * Written from the UEFI specification; no EDK2 or gnu-efi code. */
#include "efi.h"
#include <mos/bootinfo.h>
#include "uefi_font.h"     /* generated: mos_font8x16[4096] */
#include "uefi_handoff.h"  /* generated: mos_handoff[] (handoff.asm) */

#define KERNEL_PHYS 0x100000ull
#define KERNEL_VIRT 0xFFFFFFFF80100000ull
#define FONT_PHYS 0x1000ull
#define BOOTINFO_PHYS 0x5000ull
#define MMAP_PHYS 0x6000ull        /* 2 pages: up to 340 entries */
#define STUB_PHYS 0x9000ull        /* GDT, GDTR, handoff code */
#define PT_PHYS 0x20000ull         /* 7 pages, same layout as stage 2 */
#define KERNEL_SLACK (1ull << 20)  /* bss estimate for kernels without the v2 size field */

static EFI_SYSTEM_TABLE* ST;
static EFI_BOOT_SERVICES* BS;

static const EFI_GUID LOADED_IMAGE_GUID = {0x5B1B31A1, 0x9562, 0x11d2, {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID SIMPLE_FS_GUID = {0x964E5B22, 0x6459, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID FILE_INFO_GUID = {0x09576E92, 0x6D3F, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID GOP_GUID = {0x9042A9DE, 0x23DC, 0x4A38, {0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A}};
static const EFI_GUID ACPI20_GUID = {0x8868E871, 0xE4F1, 0x11d3, {0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81}};
static const EFI_GUID ACPI10_GUID = {0xEB9D2D30, 0x2D88, 0x11d3, {0x9A, 0x16, 0x00, 0x90, 0x27, 0x3F, 0xC1, 0x4D}};

/* ---------------------------------------------------------------- small helpers */
static void* mem_copy(void* d, const void* s, size_t n) {
    uint8_t* dd = (uint8_t*)d;
    const uint8_t* ss = (const uint8_t*)s;
    while (n--) *dd++ = *ss++;
    return d;
}
static void* mem_set(void* d, int v, size_t n) {
    uint8_t* dd = (uint8_t*)d;
    while (n--) *dd++ = (uint8_t)v;
    return d;
}
/* the compiler may emit calls to these */
void* memcpy(void* d, const void* s, size_t n) { return mem_copy(d, s, n); }
void* memset(void* d, int v, size_t n) { return mem_set(d, v, n); }

static int guid_eq(const EFI_GUID* a, const EFI_GUID* b) {
    const uint8_t *x = (const uint8_t*)a, *y = (const uint8_t*)b;
    for (int i = 0; i < 16; i++) if (x[i] != y[i]) return 0;
    return 1;
}

static void print(const char* s) {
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

static void print_hex(uint64_t v) {
    char b[19] = "0x";
    for (int i = 0; i < 16; i++) b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
    b[18] = 0;
    print(b);
}

static void print_dec(uint64_t v) {
    char b[24];
    int i = 23;
    b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    print(b + i);
}

static void fail(const char* what, EFI_STATUS st) {
    print("MOS uefi: error: ");
    print(what);
    print(" (status ");
    print_hex(st);
    print(")\n");
    for (;;) BS->Stall(1000000);
}

/* Pages at a fixed address, else anywhere below `limit`. */
static uint64_t alloc_at(uint64_t want, UINTN pages, uint64_t limit) {
    uint64_t a = want;
    if (BS->AllocatePages(AllocateAddress, EfiLoaderData, pages, &a) == EFI_SUCCESS) return a;
    a = limit - 1;
    EFI_STATUS st = BS->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages, &a);
    if (EFI_ERROR(st)) fail("cannot allocate low memory", st);
    return a;
}

/* ---------------------------------------------------------------- files */
static EFI_FILE_PROTOCOL* g_root;

/* Read a whole file; returns its size, or -1 if it does not exist. dest == 0: AllocatePool. */
static int64_t read_file(const CHAR16* path, void** dest, uint64_t max) {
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

/* ---------------------------------------------------------------- page tables (as stage 2) */
static void build_page_tables(void) {
    uint64_t* pt = (uint64_t*)PT_PHYS;
    mem_set(pt, 0, 7 * 4096);
    uint64_t* pml4 = pt;
    uint64_t* pdpt_low = pt + 512;
    uint64_t* pdpt_high = pt + 1024;
    uint64_t* pd = pt + 1536; /* 4 consecutive PDs: 0..4 GiB in 2 MiB pages */
    pml4[0] = (PT_PHYS + 0x1000) | 3;          /* identity */
    pml4[256] = (PT_PHYS + 0x1000) | 3;        /* direct map at 0xFFFF800000000000 */
    pml4[511] = (PT_PHYS + 0x2000) | 3;        /* kernel at 0xFFFFFFFF80000000 */
    for (int i = 0; i < 4; i++) pdpt_low[i] = (PT_PHYS + 0x3000 + 0x1000ull * i) | 3;
    pdpt_high[510] = (PT_PHYS + 0x3000) | 3;
    for (uint64_t i = 0; i < 2048; i++) pd[i] = (i << 21) | 0x83;
}

/* ---------------------------------------------------------------- memory map */
static uint32_t e820_type(uint32_t efi) {
    switch (efi) {
    case EfiLoaderCode: case EfiLoaderData: case EfiBootServicesCode: case EfiBootServicesData:
    case EfiConventionalMemory:
        return MOS_E820_USABLE;            /* free once boot services have exited */
    case EfiACPIReclaimMemory: return MOS_E820_ACPI_RECLAIM;
    case EfiACPIMemoryNVS: return MOS_E820_ACPI_NVS;
    case EfiUnusableMemory: return MOS_E820_BAD;
    default: return MOS_E820_RESERVED;     /* runtime services, MMIO, ... */
    }
}

/* Convert (merging adjacent ranges of the same type) without calling any boot service. */
static uint32_t convert_map(const uint8_t* map, UINTN size, UINTN dsize, mos_e820_entry* out, uint32_t max) {
    uint32_t n = 0;
    for (UINTN off = 0; off + dsize <= size; off += dsize) {
        const EFI_MEMORY_DESCRIPTOR* d = (const EFI_MEMORY_DESCRIPTOR*)(map + off);
        uint64_t base = d->PhysicalStart, len = d->NumberOfPages * 4096;
        uint32_t t = e820_type(d->Type);
        if (n && out[n - 1].type == t && out[n - 1].base + out[n - 1].length == base) {
            out[n - 1].length += len;
            continue;
        }
        if (n == max) break;
        out[n].base = base;
        out[n].length = len;
        out[n].type = t;
        out[n].acpi_ext = 1;
        n++;
    }
    return n;
}

/* ---------------------------------------------------------------- entry point */
EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE* st) {
    ST = st;
    BS = st->BootServices;
    BS->SetWatchdogTimer(0, 0, 0, 0);
    print("MOS uefi: loader started\n");

    EFI_LOADED_IMAGE_PROTOCOL* li;
    EFI_STATUS s = BS->HandleProtocol(image, &LOADED_IMAGE_GUID, (void**)&li);
    if (EFI_ERROR(s)) fail("LoadedImage", s);
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* fs;
    s = BS->HandleProtocol(li->DeviceHandle, &SIMPLE_FS_GUID, (void**)&fs);
    if (EFI_ERROR(s)) fail("SimpleFileSystem", s);
    s = fs->OpenVolume(fs, &g_root);
    if (EFI_ERROR(s)) fail("OpenVolume", s);

    /* boot configuration */
    uint32_t flags = 0;
    char* cfg = 0;
    int64_t cfg_len = read_file(u"\\EFI\\MOS\\BOOT.CFG", (void**)&cfg, 4096);
    for (int64_t i = 0; i + 6 <= cfg_len; i++)
        if (cfg[i] == 'f' && cfg[i + 1] == 'l' && cfg[i + 2] == 'a' && cfg[i + 3] == 'g' && cfg[i + 4] == 's' && cfg[i + 5] == '=')
            for (int64_t k = i + 6; k < cfg_len && cfg[k] >= '0' && cfg[k] <= '9'; k++) flags = flags * 10 + (uint32_t)(cfg[k] - '0');

    /* kernel at 1 MiB, plus room for its bss and early data */
    void* kbuf = 0;
    int64_t ksize = read_file(u"\\MOS\\KERNEL.BIN", &kbuf, 64ull << 20);
    if (ksize < 16) fail("\\MOS\\KERNEL.BIN not found", 0);
    const uint8_t* kh = (const uint8_t*)kbuf;
    if (kh[8] != 'M' || kh[9] != 'O' || kh[10] != 'S' || kh[11] != 'K') fail("KERNEL.BIN has no MOSK header", 0);
    uint64_t kmem = *(const uint32_t*)(kh + 12) >= 2 ? *(const uint64_t*)(kh + 16) : (uint64_t)ksize + KERNEL_SLACK;
    if (kmem < (uint64_t)ksize) kmem = (uint64_t)ksize;
    uint64_t kpages = (kmem + 4095) / 4096;   /* image + bss; the kernel places its own data in free memory */
    uint64_t kaddr = KERNEL_PHYS;
    s = BS->AllocatePages(AllocateAddress, EfiLoaderData, kpages, &kaddr);
    if (EFI_ERROR(s)) {
        static uint8_t dbg[32768];
        UINTN size = sizeof dbg, key, dsize;
        uint32_t dver;
        BS->GetMemoryMap(&size, (EFI_MEMORY_DESCRIPTOR*)dbg, &key, &dsize, &dver);
        for (UINTN off = 0; off + dsize <= size; off += dsize) {
            EFI_MEMORY_DESCRIPTOR* d = (EFI_MEMORY_DESCRIPTOR*)(dbg + off);
            if (d->PhysicalStart >= (64ull << 20)) break;
            print("  "); print_hex(d->PhysicalStart); print(" pages "); print_dec(d->NumberOfPages);
            print(" type "); print_dec(d->Type); print("\n");
        }
        fail("memory at 1 MiB is not free for the kernel", s);
    }
    mem_set((void*)KERNEL_PHYS, 0, kpages * 4096);
    mem_copy((void*)KERNEL_PHYS, kbuf, (size_t)ksize);
    print("MOS uefi: kernel ");
    print_dec((uint64_t)ksize);
    print(" bytes at 1 MiB, flags ");
    print_dec(flags);
    print("\n");

    /* framebuffer: prefer 1024x768 with 32-bit BGRX/RGBX pixels */
    uint64_t fb = 0;
    uint32_t fbw = 0, fbh = 0, fbpitch = 0;
    EFI_GRAPHICS_OUTPUT_PROTOCOL* gop = 0;
    if (BS->LocateProtocol(&GOP_GUID, 0, (void**)&gop) == EFI_SUCCESS && gop) {
        uint32_t best = gop->Mode->Mode, best_score = 0;
        for (uint32_t m = 0; m < gop->Mode->MaxMode; m++) {
            EFI_GRAPHICS_OUTPUT_MODE_INFORMATION* info;
            UINTN isz;
            if (gop->QueryMode(gop, m, &isz, &info) != EFI_SUCCESS) continue;
            if (info->PixelFormat != PixelBlueGreenRedReserved8BitPerColor) continue;
            uint32_t score = info->HorizontalResolution == 1024 && info->VerticalResolution == 768 ? 100000
                             : info->HorizontalResolution <= 1280 ? info->HorizontalResolution : 1;
            if (score > best_score) { best_score = score; best = m; }
        }
        if (best != gop->Mode->Mode) gop->SetMode(gop, best);
        if (gop->Mode->Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
            fb = gop->Mode->FrameBufferBase;
            fbw = gop->Mode->Info->HorizontalResolution;
            fbh = gop->Mode->Info->VerticalResolution;
            fbpitch = gop->Mode->Info->PixelsPerScanLine * 4;
            print("MOS uefi: framebuffer ");
            print_dec(fbw); print("x"); print_dec(fbh); print(" at "); print_hex(fb); print("\n");
        }
    }

    /* ACPI RSDP */
    uint64_t rsdp = 0;
    for (UINTN i = 0; i < st->NumberOfTableEntries; i++) {
        EFI_CONFIGURATION_TABLE* t = &st->ConfigurationTable[i];
        if (guid_eq(&t->VendorGuid, &ACPI20_GUID)) rsdp = (uint64_t)t->VendorTable;
        else if (!rsdp && guid_eq(&t->VendorGuid, &ACPI10_GUID)) rsdp = (uint64_t)t->VendorTable;
    }

    /* low memory: font, BootInfo, memory map, GDT + stub, page tables */
    uint64_t font = alloc_at(FONT_PHYS, 1, 0x100000);
    uint64_t bi_phys = alloc_at(BOOTINFO_PHYS, 1, 0x100000);
    uint64_t mmap_phys = alloc_at(MMAP_PHYS, 2, 0x100000);
    uint64_t stub = alloc_at(STUB_PHYS, 1, 0x100000);
    uint64_t pt = alloc_at(PT_PHYS, 7, 0x100000);
    if (pt != PT_PHYS) fail("page-table area 0x20000 is in use", 0);
    mem_copy((void*)font, mos_font8x16, 4096);
    build_page_tables();
    uint64_t* gdt = (uint64_t*)stub;
    gdt[0] = 0;
    gdt[1] = 0x00CF9A000000FFFFull; /* 0x08 code32 */
    gdt[2] = 0x00CF92000000FFFFull; /* 0x10 data32 */
    gdt[3] = 0x00AF9A000000FFFFull; /* 0x18 code64 */
    gdt[4] = 0x00CF92000000FFFFull; /* 0x20 data */
    uint8_t* gdtr = (uint8_t*)(stub + 48);
    *(uint16_t*)gdtr = 5 * 8 - 1;
    *(uint64_t*)(gdtr + 2) = stub;
    mem_copy((void*)(stub + 64), mos_handoff, sizeof mos_handoff);

    mos_bootinfo* bi = (mos_bootinfo*)bi_phys;
    mem_set(bi, 0, 4096);
    bi->magic = MOS_BOOTINFO_MAGIC;
    bi->version = 2;
    bi->kernel_start = KERNEL_PHYS;
    bi->kernel_end = KERNEL_PHYS + (uint64_t)ksize;
    bi->mmap_entry_size = sizeof(mos_e820_entry);
    bi->mmap_addr = mmap_phys;
    bi->fb_addr = fb;
    bi->fb_width = fbw;
    bi->fb_height = fbh;
    bi->fb_pitch = fbpitch;
    bi->fb_bpp = fb ? 32 : 0;
    bi->flags = flags;
    bi->font_addr = font;
    bi->rsdp = rsdp;
    bi->firmware = MOS_FIRMWARE_UEFI;
    print("MOS uefi: ACPI RSDP ");
    print_hex(rsdp);
    print(", exiting boot services\n");

    /* memory map + ExitBootServices (retry once if the map changed in between) */
    static uint8_t map[64 * 1024];
    for (int attempt = 0; attempt < 4; attempt++) {
        UINTN size = sizeof map, key, dsize;
        uint32_t dver;
        s = BS->GetMemoryMap(&size, (EFI_MEMORY_DESCRIPTOR*)map, &key, &dsize, &dver);
        if (EFI_ERROR(s)) fail("GetMemoryMap", s);
        bi->mmap_count = convert_map(map, size, dsize, (mos_e820_entry*)mmap_phys, 2 * 4096 / sizeof(mos_e820_entry));
        if (BS->ExitBootServices(image, key) == EFI_SUCCESS) {
            __asm__ volatile("cli");
            void (*handoff)(uint64_t, uint64_t, uint64_t, uint64_t) =
                (void (*)(uint64_t, uint64_t, uint64_t, uint64_t))(stub + 64);
            handoff(PT_PHYS, stub + 48, KERNEL_VIRT, bi_phys);
        }
    }
    fail("ExitBootServices", s);
    return s;
}
