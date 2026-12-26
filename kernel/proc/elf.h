// ELF64 executable loader: static ET_EXEC at its link address, or a static PIE (ET_DYN with
// only relative relocations) at a base the caller picks.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "mm/mm.h"

namespace proc {

struct ElfInfo {
    uint64_t entry;
    uint64_t image_end;
    uint64_t bias;          // load address minus link address (0 for ET_EXEC)
    const uint8_t* phdrs;   // program headers inside the image buffer
    uint16_t phnum;
    uint16_t phentsize;
};

// Validates and maps all PT_LOAD segments into `as`; an ET_DYN image's lowest page goes to
// dyn_base and its relocations are applied. Returns 0 or -errno.
int elf_load(mm::AddressSpace* as, const uint8_t* data, size_t len, ElfInfo* out, uint64_t dyn_base);
// Copy kernel data into another address space (pages must be mapped).
bool copy_to_space(mm::AddressSpace* as, uint64_t va, const void* src, size_t n);
bool copy_from_space(mm::AddressSpace* as, uint64_t va, void* dst, size_t n);

} // namespace proc
