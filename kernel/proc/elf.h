// ELF64 executable loader (static ET_EXEC / ET_DYN at a fixed base).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "mm/mm.h"

namespace proc {

struct ElfInfo {
    uint64_t entry;
    uint64_t image_end;
    const uint8_t* phdrs;   // program headers inside the image buffer
    uint16_t phnum;
    uint16_t phentsize;
};

// Validates and maps all PT_LOAD segments into `as`. Returns 0 or -errno.
int elf_load(mm::AddressSpace* as, const uint8_t* data, size_t len, ElfInfo* out);
// Copy kernel data into another address space (pages must be mapped).
bool copy_to_space(mm::AddressSpace* as, uint64_t va, const void* src, size_t n);

} // namespace proc
