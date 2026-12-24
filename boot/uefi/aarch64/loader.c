/* MOS UEFI loader for AArch64 (\EFI\BOOT\BOOTAA64.EFI).
 *
 * Starts the kernel Image under the Linux arm64 boot protocol, the same entry that QEMU -kernel
 * and the Raspberry Pi firmware use, so the kernel runs unchanged:
 *   1. read \EFI\MOS\BOOT.CFG and \MOS\KERNEL.BIN (the Image, 'ARM\x64' header);
 *   2. take the device tree the firmware publishes as a configuration table (on QEMU virt,
 *      AAVMF only does so when the machine has no ACPI tables: -machine virt,acpi=off);
 *   3. place the Image at a 2 MiB-aligned base + text_offset and a copy of the device tree just
 *      after it, both inside one 1 GiB block (the kernel's boot map covers only that block);
 *      the copy gains /chosen/bootargs (BOOT.CFG) and /chosen/linux,uefi-system-table;
 *   4. ExitBootServices, clean the Image and the tree to the point of coherency, switch the
 *      MMU and data cache off and jump with x0 = device tree.
 * BOOT.CFG lines: bootargs=<kernel command line> (e.g. "test" runs the self-tests).
 * Written from the UEFI specification and the Linux arm64 booting document. */
#include "efilib.h"

static const EFI_GUID FDT_GUID = {0xb1b621d5, 0xf19c, 0x41a5, {0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0}};

#define SZ_2M (2ull << 20)
#define SZ_1G (1ull << 30)

/* ---------------------------------------------------------------- configuration */
static char g_bootargs[256];

static void parse_cfg(const char* s, int64_t n) {
    for (int64_t i = 0; i < n; i++) {
        if (i && s[i - 1] != '\n') continue; /* keys start a line */
        int k = key_at(s, n, i, "bootargs=");
        if (!k) continue;
        int64_t j = i + k, o = 0;
        while (j < n && s[j] != '\n' && s[j] != '\r' && o < (int64_t)sizeof g_bootargs - 1) g_bootargs[o++] = s[j++];
        g_bootargs[o] = 0;
    }
}

/* ---------------------------------------------------------------- device tree */
#define FDT_MAGIC 0xd00dfeedu
#define FDT_BEGIN_NODE 1
#define FDT_END_NODE 2
#define FDT_PROP 3
#define FDT_NOP 4
#define FDT_END 9

static uint32_t be32(const void* p) {
    const uint8_t* b = (const uint8_t*)p;
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}
static void put_be32(void* p, uint32_t v) {
    uint8_t* b = (uint8_t*)p;
    b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16); b[2] = (uint8_t)(v >> 8); b[3] = (uint8_t)v;
}
static uint64_t str_len(const char* s) { uint64_t n = 0; while (s[n]) n++; return n; }
static int str_eq(const char* a, const char* b) { while (*a && *a == *b) a++, b++; return *a == *b; }
static uint32_t align4(uint32_t v) { return (v + 3) & ~3u; }

/* Room the patched copy may need beyond the original tree. */
#define FDT_EXTRA (512 + sizeof g_bootargs)

typedef struct { const char* name; const void* val; uint32_t len; } Prop;

/* Emit a property token at `o` (in the struct block being built); returns the new end. */
static uint8_t* emit_prop(uint8_t* o, uint32_t nameoff, const void* val, uint32_t len) {
    put_be32(o, FDT_PROP); put_be32(o + 4, len); put_be32(o + 8, nameoff);
    mem_set(o + 12, 0, align4(len));
    mem_copy(o + 12, val, len);
    return o + 12 + align4(len);
}

/* Copy the tree `src` to `dst` (at most `room` bytes) with `props` set in /chosen: existing
 * properties of those names become NOPs, the new ones open the node (a missing /chosen is
 * created). Returns the copy's size, or 0 if the tree is malformed. */
static uint32_t fdt_patch(const uint8_t* src, uint8_t* dst, uint64_t room, const Prop* props, int nprops) {
    if (be32(src) != FDT_MAGIC || be32(src + 20) < 16) return 0;
    uint32_t total = be32(src + 4), off_struct = be32(src + 8), off_strings = be32(src + 12);
    uint32_t off_rsv = be32(src + 16), size_strings = be32(src + 32), size_struct = be32(src + 36);
    if (total + FDT_EXTRA > room) return 0;
    const uint8_t* st = src + off_struct;
    const char* strs = (const char*)(src + off_strings);

    uint8_t* o = dst + 40;                                   /* header is written last */
    uint32_t new_rsv = 40;
    for (const uint8_t* r = src + off_rsv;; r += 16) {       /* reservation map, up to its 0/0 end */
        mem_copy(o, r, 16);
        o += 16;
        int end = 1;
        for (int i = 0; i < 16; i++) if (r[i]) end = 0;
        if (end) break;
        if (r + 16 > src + total) return 0;
    }
    uint32_t new_struct = (uint32_t)(o - dst);
    /* the new names go at the end of the strings block */
    uint32_t nameoff[8];
    uint32_t extra_strings = 0;
    for (int i = 0; i < nprops; i++) {
        nameoff[i] = size_strings + extra_strings;
        extra_strings += (uint32_t)str_len(props[i].name) + 1;
    }

    int depth = 0, in_chosen = 0, added = 0;
    uint32_t p = 0;
    while (p < size_struct) {
        uint32_t tok = be32(st + p);
        uint32_t start = p;
        p += 4;
        if (tok == FDT_BEGIN_NODE) {
            const char* name = (const char*)(st + p);
            p += align4((uint32_t)str_len(name) + 1);
            mem_copy(o, st + start, p - start);
            o += p - start;
            depth++;
            in_chosen = depth == 2 && str_eq(name, "chosen");
            if (in_chosen && !added) {
                for (int i = 0; i < nprops; i++) o = emit_prop(o, nameoff[i], props[i].val, props[i].len);
                added = 1;
            }
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (depth == 1 && !added) {                      /* no /chosen: add one at the end of / */
                put_be32(o, FDT_BEGIN_NODE);
                mem_copy(o + 4, "chosen\0\0", 8);
                o += 12;
                for (int i = 0; i < nprops; i++) o = emit_prop(o, nameoff[i], props[i].val, props[i].len);
                put_be32(o, FDT_END_NODE);
                o += 4;
                added = 1;
            }
            depth--;
            in_chosen = 0;
        } else if (tok == FDT_PROP) {
            uint32_t len = be32(st + p), noff = be32(st + p + 4);
            p += 8 + align4(len);
            int replaced = 0;
            for (int i = 0; in_chosen && i < nprops; i++) replaced |= str_eq(strs + noff, props[i].name);
            if (replaced) {                                  /* blank the old value out */
                for (uint32_t q = start; q < p; q += 4) { put_be32(o, FDT_NOP); o += 4; }
                continue;
            }
        } else if (tok == FDT_END) {
            mem_copy(o, st + start, 4);
            o += 4;
            break;
        } else if (tok != FDT_NOP) {
            return 0;
        }
        mem_copy(o, st + start, p - start);
        o += p - start;
    }
    uint32_t new_size_struct = (uint32_t)(o - dst) - new_struct;
    uint32_t new_strings = (uint32_t)(o - dst);
    mem_copy(o, strs, size_strings);
    o += size_strings;
    for (int i = 0; i < nprops; i++) {
        uint64_t l = str_len(props[i].name) + 1;
        mem_copy(o, props[i].name, l);
        o += l;
    }
    uint32_t new_total = align4((uint32_t)(o - dst));
    put_be32(dst, FDT_MAGIC);
    put_be32(dst + 4, new_total);
    put_be32(dst + 8, new_struct);
    put_be32(dst + 12, new_strings);
    put_be32(dst + 16, new_rsv);
    put_be32(dst + 20, 17);                                  /* version */
    put_be32(dst + 24, 16);                                  /* last compatible version */
    put_be32(dst + 28, be32(src + 28));                      /* boot CPU */
    put_be32(dst + 32, size_strings + extra_strings);
    put_be32(dst + 36, new_size_struct);
    return new_total;
}

/* ---------------------------------------------------------------- placement */
/* The lowest 2 MiB-aligned free base where `bytes` (from base + text_offset) fit inside one
 * 1 GiB block; 0 if there is none. */
static uint64_t find_base(uint64_t text_offset, uint64_t bytes) {
    static uint8_t map[32 * 1024];
    UINTN size = sizeof map, key, dsize;
    uint32_t dver;
    EFI_STATUS s = BS->GetMemoryMap(&size, (EFI_MEMORY_DESCRIPTOR*)map, &key, &dsize, &dver);
    if (EFI_ERROR(s)) fail("GetMemoryMap", s);
    uint64_t best = 0;
    for (UINTN off = 0; off + dsize <= size; off += dsize) {
        const EFI_MEMORY_DESCRIPTOR* d = (const EFI_MEMORY_DESCRIPTOR*)(map + off);
        if (d->Type != EfiConventionalMemory) continue;
        uint64_t start = d->PhysicalStart, end = start + d->NumberOfPages * 4096;
        for (uint64_t b = (start + SZ_2M - 1) & ~(SZ_2M - 1); b + text_offset + bytes <= end; b += SZ_2M) {
            uint64_t lo = b + text_offset, hi = lo + bytes - 1;
            if ((lo & ~(SZ_1G - 1)) != (hi & ~(SZ_1G - 1))) continue;
            if (!best || b < best) best = b;
            break;
        }
    }
    return best;
}

/* ---------------------------------------------------------------- hand-off */
static void clean_to_poc(uint64_t a, uint64_t n) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t line = 4ull << ((ctr >> 16) & 15);
    for (uint64_t p = a & ~(line - 1); p < a + n; p += line) __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

/* MMU and data cache off at the current EL (1, or 2 under a hypervisor-capable machine), then
 * jump: x0 = device tree, x1-x3 = 0. Runs from the firmware's identity map, so execution
 * continues at the same addresses once translation is off. */
__attribute__((noreturn)) static void enter_kernel(uint64_t entry, uint64_t dtb) {
    register uint64_t x4 __asm__("x4") = entry;
    register uint64_t x5 __asm__("x5") = dtb;
    __asm__ volatile(
        "msr daifset, #0xf\n"
        "mrs x6, CurrentEL\n"
        "cmp x6, #(2 << 2)\n"
        "b.eq 1f\n"
        "mrs x6, sctlr_el1\n"
        "bic x6, x6, #1\n"            /* M */
        "bic x6, x6, #(1 << 2)\n"     /* C */
        "msr sctlr_el1, x6\n"
        "isb\n"
        "b 2f\n"
        "1: mrs x6, sctlr_el2\n"
        "bic x6, x6, #1\n"
        "bic x6, x6, #(1 << 2)\n"
        "msr sctlr_el2, x6\n"
        "isb\n"
        "2: ic iallu\n"
        "dsb nsh\n"
        "isb\n"
        "mov x0, x5\n"
        "mov x1, xzr\n"
        "mov x2, xzr\n"
        "mov x3, xzr\n"
        "br x4\n"
        :
        : "r"(x4), "r"(x5)
        : "x0", "x1", "x2", "x3", "x6", "memory");
    __builtin_unreachable();
}

/* ---------------------------------------------------------------- entry point */
EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE* st) {
    ST = st;
    BS = st->BootServices;
    BS->SetWatchdogTimer(0, 0, 0, 0);
    print("MOS uefi: loader started (aarch64)\n");

    EFI_LOADED_IMAGE_PROTOCOL* li;
    EFI_STATUS s = BS->HandleProtocol(image, &LOADED_IMAGE_GUID, (void**)&li);
    if (EFI_ERROR(s)) fail("LoadedImage", s);
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* fs;
    s = BS->HandleProtocol(li->DeviceHandle, &SIMPLE_FS_GUID, (void**)&fs);
    if (EFI_ERROR(s)) fail("SimpleFileSystem", s);
    s = fs->OpenVolume(fs, &g_root);
    if (EFI_ERROR(s)) fail("OpenVolume", s);

    char* cfgtext = 0;
    int64_t cfg_len = read_file(u"\\EFI\\MOS\\BOOT.CFG", (void**)&cfgtext, 4096);
    if (cfg_len > 0) parse_cfg(cfgtext, cfg_len);

    void* kbuf = 0;
    int64_t ksize = read_file(u"\\MOS\\KERNEL.BIN", &kbuf, 64ull << 20);
    if (ksize < 64) fail("\\MOS\\KERNEL.BIN not found", 0);
    const uint8_t* kh = (const uint8_t*)kbuf;
    if (kh[56] != 'A' || kh[57] != 'R' || kh[58] != 'M' || kh[59] != 0x64) fail("KERNEL.BIN is not an arm64 Image", 0);
    uint64_t text_offset = *(const uint64_t*)(kh + 8), image_size = *(const uint64_t*)(kh + 16);
    if (image_size < (uint64_t)ksize) image_size = (uint64_t)ksize;

    const uint8_t* fdt = 0;
    for (UINTN i = 0; i < st->NumberOfTableEntries; i++)
        if (guid_eq(&st->ConfigurationTable[i].VendorGuid, &FDT_GUID)) fdt = (const uint8_t*)st->ConfigurationTable[i].VendorTable;
    if (!fdt || be32(fdt) != FDT_MAGIC)
        fail("the firmware publishes no device tree (ACPI-only firmware is not supported; on QEMU use -machine virt,acpi=off)", 0);
    uint64_t fdt_room = be32(fdt + 4) + FDT_EXTRA;

    uint64_t kspan = (image_size + 4095) & ~4095ull;         /* Image + bss, then the tree */
    uint64_t span = kspan + ((fdt_room + 4095) & ~4095ull);
    uint64_t base = find_base(text_offset, span);
    uint64_t pages = (text_offset + span + 4095) / 4096;
    if (!base || EFI_ERROR(s = BS->AllocatePages(AllocateAddress, EfiLoaderData, pages, &base)))
        fail("no room for the kernel inside one 1 GiB block", s);
    uint64_t kaddr = base + text_offset, dtb = kaddr + kspan;
    mem_set((void*)kaddr, 0, kspan);
    mem_copy((void*)kaddr, kbuf, (size_t)ksize);

    uint8_t systab[8];                                       /* big-endian, like every DT cell */
    for (int i = 0; i < 8; i++) systab[i] = (uint8_t)((uint64_t)st >> (56 - 8 * i));
    Prop props[2] = {{"linux,uefi-system-table", systab, 8}, {"bootargs", g_bootargs, (uint32_t)str_len(g_bootargs) + 1}};
    uint32_t dtb_size = fdt_patch(fdt, (uint8_t*)dtb, fdt_room, props, 2);
    if (!dtb_size) fail("malformed device tree", 0);

    print("MOS uefi: kernel ");
    print_dec((uint64_t)ksize);
    print(" bytes at ");
    print_hex(kaddr);
    print(", device tree at ");
    print_hex(dtb);
    print(", bootargs \"");
    print(g_bootargs);
    print("\", exiting boot services\n");

    static uint8_t map[64 * 1024];
    for (int attempt = 0; attempt < 4; attempt++) {
        UINTN size = sizeof map, key, dsize;
        uint32_t dver;
        s = BS->GetMemoryMap(&size, (EFI_MEMORY_DESCRIPTOR*)map, &key, &dsize, &dver);
        if (EFI_ERROR(s)) fail("GetMemoryMap", s);
        if (BS->ExitBootServices(image, key) == EFI_SUCCESS) {
            clean_to_poc(kaddr, kspan);
            clean_to_poc(dtb, dtb_size);
            enter_kernel(kaddr, dtb);
        }
    }
    fail("ExitBootServices", s);
    return s;
}
