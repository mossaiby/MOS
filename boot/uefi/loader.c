/* MOS UEFI loader (\EFI\BOOT\BOOTX64.EFI).
 *
 * Produces the same machine state and BootInfo as the BIOS loader (boot/x86_64/bios/stage2.asm), so the
 * kernel runs unchanged:
 *   1. read \EFI\MOS\BOOT.CFG and \MOS\KERNEL.BIN (flat image, 'MOSK' header); the kernel
 *      runs at physical 1 MiB. If the firmware still uses memory there, the image is staged
 *      elsewhere and the handoff stub moves it after ExitBootServices (only if that range is
 *      boot-services or free memory by then);
 *   2. pick a 32-bit GOP mode (the firmware's current mode, or the one BOOT.CFG asks for);
 *   3. optionally copy the MOSFS partition of the boot disk into memory (BOOT.CFG ramdisk=1):
 *      the kernel mounts it when it has no driver for the boot disk itself;
 *   4. place the 8x16 font, BootInfo (v3), a GDT, the handoff stub, a stack, the page tables
 *      and the AP start-up page in memory below 1 MiB (the kernel keeps it reserved);
 *   5. convert the UEFI memory map into E820-style entries, ExitBootServices, and jump.
 * BOOT.CFG lines: flags=N, video=native|WxH, ramdisk=0|1, stage=1 (test the staged kernel copy).
 * Written from the UEFI specification; no EDK2 or gnu-efi code. */
#include "efi.h"
#include <mos/bootinfo.h>
#include "uefi_font.h"     /* generated: mos_font8x16[4096] */
#include "uefi_handoff.h"  /* generated: mos_handoff[] (handoff.asm) */

#define KERNEL_PHYS 0x100000ull
#define KERNEL_VIRT 0xFFFFFFFF80100000ull
#define LOW_LIMIT 0x100000ull      /* boot structures stay below 1 MiB */
#define KERNEL_SLACK (1ull << 20)  /* bss estimate for kernels without the v2 size field */
#define RAMDISK_MEMTYPE 0x80000001u /* OS-defined type: reported as reserved to the kernel */

static EFI_SYSTEM_TABLE* ST;
static EFI_BOOT_SERVICES* BS;

static const EFI_GUID LOADED_IMAGE_GUID = {0x5B1B31A1, 0x9562, 0x11d2, {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID SIMPLE_FS_GUID = {0x964E5B22, 0x6459, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID FILE_INFO_GUID = {0x09576E92, 0x6D3F, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID GOP_GUID = {0x9042A9DE, 0x23DC, 0x4A38, {0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A}};
static const EFI_GUID ACPI20_GUID = {0x8868E871, 0xE4F1, 0x11d3, {0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81}};
static const EFI_GUID ACPI10_GUID = {0xEB9D2D30, 0x2D88, 0x11d3, {0x9A, 0x16, 0x00, 0x90, 0x27, 0x3F, 0xC1, 0x4D}};
static const EFI_GUID BLOCK_IO_GUID = {0x964E5B21, 0x6459, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
static const EFI_GUID DEVICE_PATH_GUID = {0x09576E91, 0x6D3F, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};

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
    if (want && BS->AllocatePages(AllocateAddress, EfiLoaderData, pages, &a) == EFI_SUCCESS) return a;
    a = limit - 1;
    EFI_STATUS st = BS->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages, &a);
    if (EFI_ERROR(st)) fail("cannot allocate memory below 1 MiB", st);
    return a;
}

/* ---------------------------------------------------------------- configuration */
typedef struct {
    uint32_t flags;
    uint32_t video_w, video_h; /* 0 = keep the firmware's (native) mode */
    int ramdisk;
    int force_stage; /* debugging aid: stage the kernel even when 1 MiB is free */
} BootCfg;

static uint32_t parse_num(const char* s, int64_t n, int64_t* i) {
    uint32_t v = 0;
    while (*i < n && s[*i] >= '0' && s[*i] <= '9') v = v * 10 + (uint32_t)(s[(*i)++] - '0');
    return v;
}

static int key_at(const char* s, int64_t n, int64_t i, const char* key) {
    int64_t k = 0;
    while (key[k]) {
        if (i + k >= n || s[i + k] != key[k]) return 0;
        k++;
    }
    return (int)k;
}

static void parse_cfg(const char* s, int64_t n, BootCfg* c) {
    for (int64_t i = 0; i < n; i++) {
        if (i && s[i - 1] != '\n') continue; /* keys start a line */
        int k;
        if ((k = key_at(s, n, i, "flags="))) {
            int64_t j = i + k;
            c->flags = parse_num(s, n, &j);
        } else if ((k = key_at(s, n, i, "ramdisk="))) {
            int64_t j = i + k;
            c->ramdisk = parse_num(s, n, &j) != 0;
        } else if ((k = key_at(s, n, i, "stage="))) {
            int64_t j = i + k;
            c->force_stage = parse_num(s, n, &j) != 0;
        } else if ((k = key_at(s, n, i, "video="))) {
            int64_t j = i + k;
            uint32_t w = parse_num(s, n, &j), h = 0;
            if (j < n && s[j] == 'x') {
                j++;
                h = parse_num(s, n, &j);
            }
            c->video_w = w && h ? w : 0; /* "native" or malformed: firmware mode */
            c->video_h = w && h ? h : 0;
        }
    }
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

/* ---------------------------------------------------------------- RAM disk */
static uint16_t dp_len(const EFI_DEVICE_PATH_PROTOCOL* n) { return (uint16_t)(n->Length[0] | n->Length[1] << 8); }
static int dp_end(const EFI_DEVICE_PATH_PROTOCOL* n) { return n->Type == 0x7F && n->SubType == 0xFF; }

/* Is `disk` (a device path) a proper prefix of `part`? */
static int dp_is_parent(const EFI_DEVICE_PATH_PROTOCOL* disk, const EFI_DEVICE_PATH_PROTOCOL* part) {
    int nodes = 0;
    while (!dp_end(disk)) {
        uint16_t l = dp_len(disk);
        if (l < 4 || dp_end(part) || dp_len(part) != l) return 0;
        const uint8_t *a = (const uint8_t*)disk, *b = (const uint8_t*)part;
        for (uint16_t i = 0; i < l; i++) if (a[i] != b[i]) return 0;
        disk = (const EFI_DEVICE_PATH_PROTOCOL*)(a + l);
        part = (const EFI_DEVICE_PATH_PROTOCOL*)(b + l);
        nodes++;
    }
    return nodes > 0 && !dp_end(part);
}

/* Copy the MOSFS partition (MBR type 0x4D) of the disk we were loaded from into memory. */
static void load_ramdisk(EFI_HANDLE part_handle, uint64_t* addr, uint64_t* size) {
    EFI_DEVICE_PATH_PROTOCOL* part_dp;
    if (BS->HandleProtocol(part_handle, &DEVICE_PATH_GUID, (void**)&part_dp) != EFI_SUCCESS) {
        print("MOS uefi: ramdisk: no device path for the boot partition\n");
        return;
    }
    UINTN count = 0;
    EFI_HANDLE* hs = 0;
    if (BS->LocateHandleBuffer(ByProtocol, &BLOCK_IO_GUID, 0, &count, &hs) != EFI_SUCCESS) return;
    EFI_BLOCK_IO_PROTOCOL* disk = 0;
    for (UINTN i = 0; i < count && !disk; i++) {
        EFI_BLOCK_IO_PROTOCOL* b;
        EFI_DEVICE_PATH_PROTOCOL* dp;
        if (BS->HandleProtocol(hs[i], &BLOCK_IO_GUID, (void**)&b) != EFI_SUCCESS) continue;
        if (b->Media->LogicalPartition || !b->Media->MediaPresent) continue;
        if (BS->HandleProtocol(hs[i], &DEVICE_PATH_GUID, (void**)&dp) != EFI_SUCCESS) continue;
        if (dp_is_parent(dp, part_dp)) disk = b;
    }
    BS->FreePool(hs);
    if (!disk || disk->Media->BlockSize != 512) {
        print("MOS uefi: ramdisk: boot disk not found (or not 512-byte sectors)\n");
        return;
    }
    static uint8_t mbr[512];
    if (disk->ReadBlocks(disk, disk->Media->MediaId, 0, 512, mbr) != EFI_SUCCESS || mbr[510] != 0x55 || mbr[511] != 0xAA)
        return;
    uint64_t lba = 0, n = 0;
    for (int i = 0; i < 4; i++) {
        const uint8_t* e = mbr + 446 + i * 16;
        if (e[4] == 0x4D) {
            lba = (uint32_t)(e[8] | e[9] << 8 | e[10] << 16 | (uint32_t)e[11] << 24);
            n = (uint32_t)(e[12] | e[13] << 8 | e[14] << 16 | (uint32_t)e[15] << 24);
            break;
        }
    }
    if (!n || lba + n > disk->Media->LastBlock + 1) {
        print("MOS uefi: ramdisk: no MOSFS partition on the boot disk\n");
        return;
    }
    uint64_t bytes = n * 512, pages = (bytes + 4095) / 4096;
    uint64_t a = 0xBFFFFFFFull; /* below the 32-bit MMIO window: cached in the kernel's direct map */
    if (BS->AllocatePages(AllocateMaxAddress, RAMDISK_MEMTYPE, pages, &a) != EFI_SUCCESS) {
        print("MOS uefi: ramdisk: not enough memory\n");
        return;
    }
    print("MOS uefi: copying the root file system to memory (");
    print_dec(bytes >> 20);
    print(" MiB) ...\n");
    const uint64_t chunk = 2048; /* sectors: 1 MiB per request */
    for (uint64_t off = 0; off < n; off += chunk) {
        uint64_t k = n - off < chunk ? n - off : chunk;
        EFI_STATUS st = disk->ReadBlocks(disk, disk->Media->MediaId, lba + off, (UINTN)(k * 512), (uint8_t*)a + off * 512);
        if (EFI_ERROR(st)) {
            print("MOS uefi: ramdisk: read error, continuing without it\n");
            BS->FreePages(a, pages);
            return;
        }
    }
    *addr = a;
    *size = bytes;
}

/* ---------------------------------------------------------------- page tables (as stage 2) */
static void build_page_tables(uint64_t pt_phys) {
    uint64_t* pt = (uint64_t*)pt_phys;
    mem_set(pt, 0, 7 * 4096);
    uint64_t* pml4 = pt;
    uint64_t* pdpt_low = pt + 512;
    uint64_t* pdpt_high = pt + 1024;
    uint64_t* pd = pt + 1536; /* 4 consecutive PDs: 0..4 GiB in 2 MiB pages */
    pml4[0] = (pt_phys + 0x1000) | 3;          /* identity */
    pml4[256] = (pt_phys + 0x1000) | 3;        /* direct map at 0xFFFF800000000000 */
    pml4[511] = (pt_phys + 0x2000) | 3;        /* kernel at 0xFFFFFFFF80000000 */
    for (int i = 0; i < 4; i++) pdpt_low[i] = (pt_phys + 0x3000 + 0x1000ull * i) | 3;
    pdpt_high[510] = (pt_phys + 0x3000) | 3;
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
    default: return MOS_E820_RESERVED;     /* runtime services, MMIO, the RAM disk, ... */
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

/* After ExitBootServices, may [base, base+len) be overwritten? (only loader, boot-services and
 * free memory; never runtime services, ACPI or reserved ranges). Must not call boot services. */
static int range_reclaimable(const uint8_t* map, UINTN size, UINTN dsize, uint64_t base, uint64_t len) {
    uint64_t covered = base, end = base + len;
    for (int pass = 0; pass < 64 && covered < end; pass++) {
        int progressed = 0;
        for (UINTN off = 0; off + dsize <= size && covered < end; off += dsize) {
            const EFI_MEMORY_DESCRIPTOR* d = (const EFI_MEMORY_DESCRIPTOR*)(map + off);
            uint64_t s = d->PhysicalStart, e = s + d->NumberOfPages * 4096;
            if (covered < s || covered >= e) continue;
            if (e820_type(d->Type) != MOS_E820_USABLE) return 0;
            covered = e;
            progressed = 1;
        }
        if (!progressed) return 0; /* hole in the map */
    }
    return covered >= end;
}

/* ---------------------------------------------------------------- graphics */
static int pixel_ok(const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION* i) {
    if (i->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) return 1;
    return i->PixelFormat == PixelBitMask && i->PixelMask[0] == 0xFF0000 && i->PixelMask[1] == 0xFF00 &&
           i->PixelMask[2] == 0xFF; /* same layout as BGRX */
}

static void setup_video(const BootCfg* cfg, uint64_t* fb, uint32_t* w, uint32_t* h, uint32_t* pitch) {
    EFI_GRAPHICS_OUTPUT_PROTOCOL* gop = 0;
    if (BS->LocateProtocol(&GOP_GUID, 0, (void**)&gop) != EFI_SUCCESS || !gop) {
        print("MOS uefi: no graphics output; text console only\n");
        return;
    }
    uint32_t cur = gop->Mode->Mode, best = cur;
    int cur_ok = pixel_ok(gop->Mode->Info);
    uint64_t best_score = 0;
    for (uint32_t m = 0; m < gop->Mode->MaxMode; m++) {
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION* info;
        UINTN isz;
        if (gop->QueryMode(gop, m, &isz, &info) != EFI_SUCCESS || !pixel_ok(info)) continue;
        uint32_t mw = info->HorizontalResolution, mh = info->VerticalResolution;
        uint64_t score;
        if (cfg->video_w) /* requested size; else the closest smaller one */
            score = mw == cfg->video_w && mh == cfg->video_h ? ~0ull
                    : (mw <= cfg->video_w && mh <= cfg->video_h) ? (uint64_t)mw * mh : 1;
        else /* native: keep the firmware's mode (the panel's own resolution on laptops) */
            score = m == cur ? ~0ull : mw <= 1920 ? (uint64_t)mw * mh : 1;
        if (score > best_score) {
            best_score = score;
            best = m;
        }
    }
    if (best != cur || !cur_ok) {
        if (gop->SetMode(gop, best) != EFI_SUCCESS && !cur_ok) {
            print("MOS uefi: cannot set a 32-bit graphics mode\n");
            return;
        }
    }
    if (!pixel_ok(gop->Mode->Info)) return;
    *fb = gop->Mode->FrameBufferBase;
    *w = gop->Mode->Info->HorizontalResolution;
    *h = gop->Mode->Info->VerticalResolution;
    *pitch = gop->Mode->Info->PixelsPerScanLine * 4;
    print("MOS uefi: framebuffer ");
    print_dec(*w); print("x"); print_dec(*h); print(" at "); print_hex(*fb); print("\n");
}

/* Parameters for the handoff stub (handoff.asm); lives in the stub page. */
typedef struct {
    uint64_t cr3, entry, bootinfo, stack_top;
    uint64_t copy_src, copy_dst, copy_len, zero_len; /* staged kernel: moved after ExitBootServices */
    uint16_t gdtr_limit;
    uint64_t gdtr_base;
} __attribute__((packed)) Handoff;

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
    BootCfg cfg = {0, 0, 0, 0, 0};
    char* cfgtext = 0;
    int64_t cfg_len = read_file(u"\\EFI\\MOS\\BOOT.CFG", (void**)&cfgtext, 4096);
    if (cfg_len > 0) parse_cfg(cfgtext, cfg_len, &cfg);

    /* kernel: at 1 MiB if the firmware lets us have it now, else staged below 4 GiB */
    void* kbuf = 0;
    int64_t ksize = read_file(u"\\MOS\\KERNEL.BIN", &kbuf, 64ull << 20);
    if (ksize < 16) fail("\\MOS\\KERNEL.BIN not found", 0);
    const uint8_t* kh = (const uint8_t*)kbuf;
    if (kh[8] != 'M' || kh[9] != 'O' || kh[10] != 'S' || kh[11] != 'K') fail("KERNEL.BIN has no MOSK header", 0);
    uint64_t kmem = *(const uint32_t*)(kh + 12) >= 2 ? *(const uint64_t*)(kh + 16) : (uint64_t)ksize + KERNEL_SLACK;
    if (kmem < (uint64_t)ksize) kmem = (uint64_t)ksize;
    uint64_t kpages = (kmem + 4095) / 4096;   /* image + bss; the kernel places its own data in free memory */
    uint64_t kaddr = KERNEL_PHYS, stage = 0;
    s = cfg.force_stage ? EFI_NOT_FOUND : BS->AllocatePages(AllocateAddress, EfiLoaderData, kpages, &kaddr);
    if (EFI_ERROR(s)) {
        stage = 0xFFFFFFFFull;
        s = BS->AllocatePages(AllocateMaxAddress, EfiLoaderData, kpages, &stage);
        if (EFI_ERROR(s)) fail("no memory below 4 GiB for the kernel", s);
        mem_set((void*)stage, 0, kpages * 4096);
        mem_copy((void*)stage, kbuf, (size_t)ksize);
        print("MOS uefi: 1 MiB is still in use by the firmware; kernel staged at ");
        print_hex(stage);
        print("\n");
    } else {
        mem_set((void*)KERNEL_PHYS, 0, kpages * 4096);
        mem_copy((void*)KERNEL_PHYS, kbuf, (size_t)ksize);
    }
    print("MOS uefi: kernel ");
    print_dec((uint64_t)ksize);
    print(" bytes, flags ");
    print_dec(cfg.flags);
    print("\n");

    uint64_t fb = 0;
    uint32_t fbw = 0, fbh = 0, fbpitch = 0;
    setup_video(&cfg, &fb, &fbw, &fbh, &fbpitch);

    /* ACPI RSDP */
    uint64_t rsdp = 0;
    for (UINTN i = 0; i < st->NumberOfTableEntries; i++) {
        EFI_CONFIGURATION_TABLE* t = &st->ConfigurationTable[i];
        if (guid_eq(&t->VendorGuid, &ACPI20_GUID)) rsdp = (uint64_t)t->VendorTable;
        else if (!rsdp && guid_eq(&t->VendorGuid, &ACPI10_GUID)) rsdp = (uint64_t)t->VendorTable;
    }

    uint64_t rd_addr = 0, rd_size = 0;
    if (cfg.ramdisk) load_ramdisk(li->DeviceHandle, &rd_addr, &rd_size);

    /* below 1 MiB (preferred addresses as with the BIOS loader): font, BootInfo, memory map,
     * GDT + stub + parameters, stack, page tables, AP start-up page */
    uint64_t font = alloc_at(0x1000, 1, LOW_LIMIT);
    uint64_t bi_phys = alloc_at(MOS_BOOTINFO_PHYS, 1, LOW_LIMIT);
    uint64_t mmap_phys = alloc_at(0x6000, 2, LOW_LIMIT);   /* up to 340 entries */
    uint64_t tramp = alloc_at(0x8000, 1, LOW_LIMIT);
    uint64_t stub = alloc_at(0x9000, 1, LOW_LIMIT);
    uint64_t stack = alloc_at(0, 4, LOW_LIMIT);
    uint64_t pt = alloc_at(0x20000, 7, LOW_LIMIT);
    mem_copy((void*)font, mos_font8x16, 4096);
    build_page_tables(pt);
    uint64_t* gdt = (uint64_t*)stub;
    gdt[0] = 0;
    gdt[1] = 0x00CF9A000000FFFFull; /* 0x08 code32 */
    gdt[2] = 0x00CF92000000FFFFull; /* 0x10 data32 */
    gdt[3] = 0x00AF9A000000FFFFull; /* 0x18 code64 */
    gdt[4] = 0x00CF92000000FFFFull; /* 0x20 data */
    Handoff* ho = (Handoff*)(stub + 64);
    mem_set(ho, 0, sizeof *ho);
    ho->cr3 = pt;
    ho->entry = KERNEL_VIRT;
    ho->bootinfo = bi_phys;
    ho->stack_top = stack + 4 * 4096;
    ho->gdtr_limit = 5 * 8 - 1;
    ho->gdtr_base = stub;
    if (stage) {
        ho->copy_src = stage;
        ho->copy_dst = KERNEL_PHYS;
        ho->copy_len = (uint64_t)ksize;
        ho->zero_len = kpages * 4096 - (uint64_t)ksize;
    }
    mem_copy((void*)(stub + 256), mos_handoff, sizeof mos_handoff);

    mos_bootinfo* bi = (mos_bootinfo*)bi_phys;
    mem_set(bi, 0, 4096);
    bi->magic = MOS_BOOTINFO_MAGIC;
    bi->version = 3;
    bi->kernel_start = KERNEL_PHYS;
    bi->kernel_end = KERNEL_PHYS + (uint64_t)ksize;
    bi->mmap_entry_size = sizeof(mos_e820_entry);
    bi->mmap_addr = mmap_phys;
    bi->fb_addr = fb;
    bi->fb_width = fbw;
    bi->fb_height = fbh;
    bi->fb_pitch = fbpitch;
    bi->fb_bpp = fb ? 32 : 0;
    bi->flags = cfg.flags;
    bi->font_addr = font;
    bi->rsdp = rsdp;
    bi->firmware = MOS_FIRMWARE_UEFI;
    bi->ap_trampoline = (uint32_t)tramp;
    bi->ramdisk_addr = rd_addr;
    bi->ramdisk_size = rd_size;
    print("MOS uefi: ACPI RSDP ");
    print_hex(rsdp);
    if (rd_size) {
        print(", ramdisk at ");
        print_hex(rd_addr);
    }
    print(", exiting boot services\n");

    /* memory map + ExitBootServices (retried if the map changed in between) */
    static uint8_t map[64 * 1024];
    for (int attempt = 0; attempt < 4; attempt++) {
        UINTN size = sizeof map, key, dsize;
        uint32_t dver;
        s = BS->GetMemoryMap(&size, (EFI_MEMORY_DESCRIPTOR*)map, &key, &dsize, &dver);
        if (EFI_ERROR(s)) fail("GetMemoryMap", s);
        if (stage && !range_reclaimable(map, size, dsize, KERNEL_PHYS, kpages * 4096)) {
            print("MOS uefi: kernel range ");
            print_hex(KERNEL_PHYS);
            print(" + ");
            print_hex(kpages * 4096);
            print(" overlaps:\n");
            for (UINTN off = 0; off + dsize <= size; off += dsize) {
                const EFI_MEMORY_DESCRIPTOR* d = (const EFI_MEMORY_DESCRIPTOR*)(map + off);
                uint64_t e = d->PhysicalStart + d->NumberOfPages * 4096;
                if (e <= KERNEL_PHYS || d->PhysicalStart >= KERNEL_PHYS + kpages * 4096) continue;
                print("  "); print_hex(d->PhysicalStart); print(" pages "); print_dec(d->NumberOfPages);
                print(" type "); print_dec(d->Type); print("\n");
            }
            fail("the firmware keeps memory at 1 MiB reserved; the kernel cannot be placed", 0);
        }
        bi->mmap_count = convert_map(map, size, dsize, (mos_e820_entry*)mmap_phys, 2 * 4096 / sizeof(mos_e820_entry));
        if (BS->ExitBootServices(image, key) == EFI_SUCCESS) {
            __asm__ volatile("cli");
            void (*handoff)(Handoff*) = (void (*)(Handoff*))(stub + 256);
            handoff(ho);
        }
    }
    fail("ExitBootServices", s);
    return s;
}
