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

#define ElfW(type) Elf64_##type

struct dl_phdr_info {
    Elf64_Addr dlpi_addr;           /* load bias */
    const char* dlpi_name;          /* "" for the program */
    const Elf64_Phdr* dlpi_phdr;
    Elf64_Half dlpi_phnum;
    unsigned long long dlpi_adds, dlpi_subs;
    size_t dlpi_tls_modid;
    void* dlpi_tls_data;
};

int dl_iterate_phdr(int (*callback)(struct dl_phdr_info* info, size_t size, void* data), void* data);

#ifdef __cplusplus
}
#endif
#endif
