#include "proc/elf.h"
#include "proc/process.h"
#include "arch/arch.h"
#include "core/log.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace proc {

struct __attribute__((packed)) Elf64Ehdr {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct __attribute__((packed)) Elf64Phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

struct __attribute__((packed)) Elf64Dyn {
    int64_t tag;
    uint64_t val;
};

struct __attribute__((packed)) Elf64Rela {
    uint64_t offset, info;
    int64_t addend;
};

#if defined(__arm__)
// ARMv7: ELF32. A static PIE carries REL relocations (the addend is the word in place).
struct __attribute__((packed)) Elf32Ehdr {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint32_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct __attribute__((packed)) Elf32Phdr {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};
struct __attribute__((packed)) Elf32Dyn {
    int32_t tag;
    uint32_t val;
};
struct __attribute__((packed)) Elf32Rel {
    uint32_t offset, info;
};
using Ehdr = Elf32Ehdr;
using Phdr = Elf32Phdr;
using UWord = uint32_t;
constexpr uint8_t ELF_CLASS = 1;
#else
using Ehdr = Elf64Ehdr;
using Phdr = Elf64Phdr;
using UWord = uint64_t;
constexpr uint8_t ELF_CLASS = 2;
#endif

constexpr uint32_t PT_LOAD = 1, PT_DYNAMIC = 2;
constexpr uint32_t PF_X = 1, PF_W = 2;
constexpr int64_t DT_NULL = 0, DT_PLTRELSZ = 2, DT_RELA = 7, DT_RELASZ = 8, DT_RELAENT = 9, DT_REL = 17, DT_RELSZ = 18,
                  DT_PLTREL = 20, DT_TEXTREL = 22, DT_JMPREL = 23, DT_RELRSZ = 35, DT_RELR = 36, DT_RELRENT = 37;
// the one relocation a static PIE needs: *where = base + addend
#if defined(__x86_64__)
constexpr uint32_t R_RELATIVE = 8;
#elif defined(__arm__)
constexpr uint32_t R_RELATIVE = 23;    // R_ARM_RELATIVE
#else
constexpr uint32_t R_RELATIVE = 1027;
#endif

bool copy_to_space(mm::AddressSpace* as, uint64_t va, const void* src, size_t n) {
    const uint8_t* s = (const uint8_t*)src;
    while (n) {
        uint64_t pa = mm::translate(as, va);
        if (!pa) return false;
        size_t chunk = mm::PAGE_SIZE - (va & (mm::PAGE_SIZE - 1));
        if (chunk > n) chunk = n;
        memcpy(mm::phys_to_virt(pa), s, chunk);
        arch::sync_icache((uint64_t)mm::phys_to_virt(pa), chunk);
        s += chunk;
        va += chunk;
        n -= chunk;
    }
    return true;
}

// The file bytes behind [va, va + n) of the unrelocated image, or nullptr.
static const uint8_t* file_at(const uint8_t* data, size_t len, uint64_t va, uint64_t n) {
    auto* eh = (const Ehdr*)data;
    auto* ph = (const Phdr*)(data + eh->phoff);
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type != PT_LOAD || va < ph[i].vaddr || va - ph[i].vaddr > ph[i].filesz ||
            n > ph[i].filesz - (va - ph[i].vaddr))
            continue;
        return data + ph[i].offset + (va - ph[i].vaddr);
    }
    return nullptr;
}

static bool reloc_word(mm::AddressSpace* as, uint64_t base, uint64_t lo, uint64_t hi, uint64_t off,
                       uint64_t value) {
    constexpr uint64_t W = sizeof(UWord);
    if (off < lo || off > hi - W || (off & (W - 1))) return false; // only inside the image, aligned
    UWord v = (UWord)value;
    return copy_to_space(as, base + off, &v, W);
}

#if defined(__arm__)
static bool reloc_add(mm::AddressSpace* as, uint64_t base, uint64_t lo, uint64_t hi, uint64_t off) {
    uint32_t v = 0;
    return copy_from_space(as, base + off, &v, 4) && reloc_word(as, base, lo, hi, off, v + base);
}

// ELF32: R_ARM_RELATIVE entries as DT_REL (*where += base) and/or DT_RELR.
static int relocate(mm::AddressSpace* as, const uint8_t* data, size_t len, const Phdr* dynph,
                    uint64_t base, uint64_t lo, uint64_t hi) {
    if (dynph->offset > len || dynph->filesz > len - dynph->offset) return -MOS_ENOEXEC;
    auto* dyn = (const Elf32Dyn*)(data + dynph->offset);
    size_t ndyn = dynph->filesz / sizeof(Elf32Dyn);
    uint64_t rel = 0, relsz = 0, relent = sizeof(Elf32Rel), relr = 0, relrsz = 0, relrent = 4;
    uint64_t jmprel = 0, pltrelsz = 0, pltrel = DT_REL;
    for (size_t i = 0; i < ndyn && dyn[i].tag != DT_NULL; i++) {
        switch (dyn[i].tag) {
        case DT_REL: rel = dyn[i].val; break;
        case DT_RELSZ: relsz = dyn[i].val; break;
        case 19 /* DT_RELENT */: relent = dyn[i].val; break;
        case DT_JMPREL: jmprel = dyn[i].val; break;
        case DT_PLTRELSZ: pltrelsz = dyn[i].val; break;
        case DT_PLTREL: pltrel = dyn[i].val; break;
        case DT_RELR: relr = dyn[i].val; break;
        case DT_RELRSZ: relrsz = dyn[i].val; break;
        case DT_RELRENT: relrent = dyn[i].val; break;
        case DT_RELA: case DT_RELASZ: case DT_TEXTREL: return -MOS_ENOEXEC;
        }
    }
    if (relent != sizeof(Elf32Rel) || (pltrelsz && pltrel != DT_REL)) return -MOS_ENOEXEC;
    // unlike RELA, a REL entry must not be applied twice: skip a JMPREL table inside DT_REL
    bool jmp_inside = jmprel >= rel && jmprel + pltrelsz <= rel + relsz;
    const uint64_t tabs[2][2] = {{rel, relsz}, {jmp_inside ? 0 : jmprel, jmp_inside ? 0 : pltrelsz}};
    for (auto& t : tabs) {
        if (!t[1]) continue;
        auto* r = (const Elf32Rel*)file_at(data, len, t[0], t[1]);
        if (!r) return -MOS_ENOEXEC;
        for (uint64_t i = 0; i < t[1] / sizeof(Elf32Rel); i++) {
            uint32_t type = r[i].info & 0xFF;
            if (type == 0) continue; // R_ARM_NONE
            if (type != R_RELATIVE || (r[i].info >> 8)) return -MOS_ENOEXEC; // needs a dynamic linker
            if (!reloc_add(as, base, lo, hi, r[i].offset)) return -MOS_ENOEXEC;
        }
    }
    if (relrsz) { // packed relative relocations: an address, then 31-bit bitmaps of the following words
        if (relrent != 4) return -MOS_ENOEXEC;
        auto* r = (const uint32_t*)file_at(data, len, relr, relrsz);
        if (!r) return -MOS_ENOEXEC;
        uint64_t where = 0;
        for (uint64_t i = 0; i < relrsz / 4; i++) {
            uint32_t e = r[i];
            if (!(e & 1)) {
                if (!reloc_add(as, base, lo, hi, e)) return -MOS_ENOEXEC;
                where = (uint64_t)e + 4;
                continue;
            }
            for (int b = 0; (e >>= 1) != 0; b++)
                if ((e & 1) && !reloc_add(as, base, lo, hi, where + (uint64_t)b * 4)) return -MOS_ENOEXEC;
            where += 31 * 4;
        }
    }
    return 0;
}
#else
// Applies a static PIE's relocations (all R_*_RELATIVE, as DT_RELA and/or DT_RELR) to the
// image loaded at `base`. [lo, hi) is the image's unrelocated extent.
static int relocate(mm::AddressSpace* as, const uint8_t* data, size_t len, const Elf64Phdr* dynph,
                    uint64_t base, uint64_t lo, uint64_t hi) {
    if (dynph->offset > len || dynph->filesz > len - dynph->offset) return -MOS_ENOEXEC;
    auto* dyn = (const Elf64Dyn*)(data + dynph->offset);
    size_t ndyn = dynph->filesz / sizeof(Elf64Dyn);
    uint64_t rela = 0, relasz = 0, relaent = sizeof(Elf64Rela), relr = 0, relrsz = 0, relrent = 8;
    uint64_t jmprel = 0, pltrelsz = 0, pltrel = DT_RELA;
    for (size_t i = 0; i < ndyn && dyn[i].tag != DT_NULL; i++) {
        switch (dyn[i].tag) {
        case DT_RELA: rela = dyn[i].val; break;
        case DT_RELASZ: relasz = dyn[i].val; break;
        case DT_RELAENT: relaent = dyn[i].val; break;
        case DT_JMPREL: jmprel = dyn[i].val; break;
        case DT_PLTRELSZ: pltrelsz = dyn[i].val; break;
        case DT_PLTREL: pltrel = dyn[i].val; break;
        case DT_RELR: relr = dyn[i].val; break;
        case DT_RELRSZ: relrsz = dyn[i].val; break;
        case DT_RELRENT: relrent = dyn[i].val; break;
        case DT_REL: case DT_RELSZ: case DT_TEXTREL: return -MOS_ENOEXEC; // not produced for ELF64 PIE
        }
    }
    if (relaent != sizeof(Elf64Rela) || (pltrelsz && pltrel != DT_RELA)) return -MOS_ENOEXEC;
    // DT_RELA, and DT_JMPREL too: ld may count a RELATIVE entry there (both are RELA; applying
    // an entry twice is harmless, it stores base + addend)
    const uint64_t tabs[2][2] = {{rela, relasz}, {jmprel, pltrelsz}};
    for (auto& t : tabs) {
        if (!t[1]) continue;
        auto* r = (const Elf64Rela*)file_at(data, len, t[0], t[1]);
        if (!r) return -MOS_ENOEXEC;
        for (uint64_t i = 0; i < t[1] / sizeof(Elf64Rela); i++) {
            uint32_t type = (uint32_t)r[i].info;
            if (type == 0) continue; // R_*_NONE
            if (type != R_RELATIVE || (r[i].info >> 32)) return -MOS_ENOEXEC; // needs a dynamic linker
            if (!reloc_word(as, base, lo, hi, r[i].offset, base + r[i].addend)) return -MOS_ENOEXEC;
        }
    }
    if (relrsz) { // packed relative relocations: an address, then bitmaps of the following words
        if (relrent != 8) return -MOS_ENOEXEC;
        auto* r = (const uint64_t*)file_at(data, len, relr, relrsz);
        if (!r) return -MOS_ENOEXEC;
        uint64_t where = 0;
        for (uint64_t i = 0; i < relrsz / 8; i++) {
            uint64_t e = r[i];
            if (!(e & 1)) {
                uint64_t v = 0;
                if (!copy_from_space(as, base + e, &v, 8) || !reloc_word(as, base, lo, hi, e, v + base))
                    return -MOS_ENOEXEC;
                where = e + 8;
                continue;
            }
            for (int b = 0; (e >>= 1) != 0; b++) {
                if (!(e & 1)) continue;
                uint64_t off = where + (uint64_t)b * 8, v = 0;
                if (!copy_from_space(as, base + off, &v, 8) || !reloc_word(as, base, lo, hi, off, v + base))
                    return -MOS_ENOEXEC;
            }
            where += 63 * 8;
        }
    }
    return 0;
}

#endif

bool copy_from_space(mm::AddressSpace* as, uint64_t va, void* dst, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    while (n) {
        uint64_t pa = mm::translate(as, va);
        if (!pa) return false;
        size_t chunk = mm::PAGE_SIZE - (va & (mm::PAGE_SIZE - 1));
        if (chunk > n) chunk = n;
        memcpy(d, mm::phys_to_virt(pa), chunk);
        d += chunk;
        va += chunk;
        n -= chunk;
    }
    return true;
}

int elf_load(mm::AddressSpace* as, const uint8_t* data, size_t len, ElfInfo* out, uint64_t dyn_base) {
    if (len < sizeof(Ehdr)) return -MOS_ENOEXEC;
    auto* eh = (const Ehdr*)data;
    if (memcmp(eh->ident, "\x7f" "ELF", 4) || eh->ident[4] != ELF_CLASS || eh->ident[5] != 1 /*LE*/)
        return -MOS_ENOEXEC;
    if (eh->machine != arch::ELF_MACHINE || (eh->type != 2 && eh->type != 3)) return -MOS_ENOEXEC;
    if (eh->phentsize != sizeof(Phdr) || eh->phoff > len ||
        (uint64_t)eh->phnum * sizeof(Phdr) > len - eh->phoff) // no wrap-around
        return -MOS_ENOEXEC;
    auto* ph = (const Phdr*)(data + eh->phoff);
    uint64_t lo = ~0ull, hi = 0;    // the image's unrelocated extent
    const Phdr* dynph = nullptr;
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type == PT_DYNAMIC) dynph = &ph[i];
        if (ph[i].type != PT_LOAD || ph[i].memsz == 0) continue;
        if (ph[i].vaddr < lo) lo = ph[i].vaddr;
        if ((uint64_t)ph[i].vaddr + ph[i].memsz > hi) hi = (uint64_t)ph[i].vaddr + ph[i].memsz;
    }
    if (hi <= lo) return -MOS_ENOEXEC;
    // ET_DYN (a static PIE) goes wherever the caller chose; its lowest page lands on dyn_base
    uint64_t base = eh->type == 3 ? dyn_base - mm::align_down(lo, mm::PAGE_SIZE) : 0;
    uint64_t end = 0;
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type != PT_LOAD || ph[i].memsz == 0) continue;
        uint64_t va = ph[i].vaddr + base;
        if (ph[i].filesz > ph[i].memsz || ph[i].offset > len || ph[i].filesz > len - ph[i].offset) return -MOS_ENOEXEC;
        if (va < 0x1000 || va + ph[i].memsz > USER_IMAGE_LIMIT || va + ph[i].memsz < va) return -MOS_ENOEXEC;
        uint64_t fl = mm::PTE_USER;
        if (ph[i].flags & PF_W) fl |= mm::PTE_WRITE;
        if (!(ph[i].flags & PF_X)) fl |= mm::PTE_NX;
        if (!mm::map_user_range(as, va, ph[i].memsz, fl)) return -MOS_ENOMEM;
        // Segments sharing a page: make shared pages writable/executable as needed.
        for (uint64_t p = mm::align_down(va, mm::PAGE_SIZE); p < va + ph[i].memsz; p += mm::PAGE_SIZE) {
            uint64_t old = 0;
            uint64_t pa = mm::translate(as, p, &old);
            uint64_t merged = (old | fl) & ~mm::PTE_NX;
            if ((old & mm::PTE_NX) && (fl & mm::PTE_NX)) merged |= mm::PTE_NX;
            mm::map_page(as, p, pa, (merged & ~mm::PTE_ADDR_MASK) | mm::PTE_USER);
        }
        if (!copy_to_space(as, va, data + ph[i].offset, ph[i].filesz)) return -MOS_EFAULT;
        if (va + ph[i].memsz > end) end = va + ph[i].memsz;
    }
    if (!end) return -MOS_ENOEXEC;
    if (eh->type == 3 && dynph) {
        int r = relocate(as, data, len, dynph, base, lo, hi);
        if (r < 0) return r;
    }
    out->bias = base;
    out->entry = eh->entry + base;
    out->phdrs = data + eh->phoff;
    out->phnum = eh->phnum;
    out->phentsize = eh->phentsize;
    out->image_end = mm::align_up(end, mm::PAGE_SIZE);
    return 0;
}

} // namespace proc
