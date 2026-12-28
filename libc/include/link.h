#ifndef _LINK_H
#define _LINK_H
/* Program headers of the running program (dl_iterate_phdr), for unwinders such as GCC's
   libgcc. MOS programs are single static images: the callback sees one object. */
#include <stddef.h>
#include <stdint.h>
#include <elf.h>
#ifdef __cplusplus
extern "C" {
#endif

#if defined(__arm__)
#define ElfW(type) Elf32_##type
#else
#define ElfW(type) Elf64_##type
#endif

struct dl_phdr_info {
    ElfW(Addr) dlpi_addr;           /* load bias */
    const char* dlpi_name;          /* "" for the program */
    const ElfW(Phdr)* dlpi_phdr;
    ElfW(Half) dlpi_phnum;
    unsigned long long dlpi_adds, dlpi_subs;
    size_t dlpi_tls_modid;
    void* dlpi_tls_data;
};

int dl_iterate_phdr(int (*callback)(struct dl_phdr_info* info, size_t size, void* data), void* data);

#ifdef __cplusplus
}
#endif
#endif
