#include "proc/elf.h"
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

constexpr uint32_t PT_LOAD = 1;
constexpr uint32_t PF_X = 1, PF_W = 2;
constexpr uint64_t DYN_BASE = 0x400000;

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

int elf_load(mm::AddressSpace* as, const uint8_t* data, size_t len, ElfInfo* out) {
    if (len < sizeof(Elf64Ehdr)) return -MOS_ENOEXEC;
    auto* eh = (const Elf64Ehdr*)data;
    if (memcmp(eh->ident, "\x7f" "ELF", 4) || eh->ident[4] != 2 /*64-bit*/ || eh->ident[5] != 1 /*LE*/)
        return -MOS_ENOEXEC;
    if (eh->machine != arch::ELF_MACHINE || (eh->type != 2 && eh->type != 3)) return -MOS_ENOEXEC;
    if (eh->phentsize != sizeof(Elf64Phdr) || eh->phoff > len ||
        (uint64_t)eh->phnum * sizeof(Elf64Phdr) > len - eh->phoff) // no wrap-around
        return -MOS_ENOEXEC;
    uint64_t base = eh->type == 3 ? DYN_BASE : 0;
    uint64_t end = 0;
    auto* ph = (const Elf64Phdr*)(data + eh->phoff);
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type != PT_LOAD || ph[i].memsz == 0) continue;
        uint64_t va = ph[i].vaddr + base;
        if (ph[i].filesz > ph[i].memsz || ph[i].offset > len || ph[i].filesz > len - ph[i].offset) return -MOS_ENOEXEC;
        if (va < 0x1000 || va + ph[i].memsz > 0x00007F0000000000ull || va + ph[i].memsz < va) return -MOS_ENOEXEC;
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
    out->entry = eh->entry + base;
    out->phdrs = data + eh->phoff;
    out->phnum = eh->phnum;
    out->phentsize = eh->phentsize;
    out->image_end = mm::align_up(end, mm::PAGE_SIZE);
    return 0;
}

} // namespace proc
