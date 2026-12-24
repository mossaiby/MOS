#include "syscall/uaccess.h"
#include "proc/process.h"
#include "mm/mm.h"
#include "arch/x86_64/cpu.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace sys {

bool user_range_ok(uint64_t addr, size_t n, bool write) {
    proc::Process* p = proc::current();
    if (!p) return false;
    if (n == 0) return true;
    if (addr + n < addr || addr + n > mm::USER_TOP || addr < 0x1000) return false;
    for (uint64_t pg = mm::align_down(addr, mm::PAGE_SIZE); pg < addr + n; pg += mm::PAGE_SIZE) {
        uint64_t fl = 0;
        if (!mm::translate(p->as, pg, &fl)) {
            if (!proc::handle_user_page_fault(pg, write ? 2 : 0)) return false;
            mm::translate(p->as, pg, &fl);
        }
        if (!(fl & mm::PTE_USER)) return false;
        if (write && !(fl & mm::PTE_WRITE) && !((fl & mm::PTE_COW) && proc::resolve_cow(p, pg))) return false;
    }
    return true;
}

int user_memcpy(void* dst, const void* src, size_t n) {
    arch::user_access_begin();
    uint64_t left = arch::arch_copy_user(dst, src, n);
    arch::user_access_end();
    return left ? -MOS_EFAULT : 0;
}

int copy_from_user(void* dst, const void* usrc, size_t n) {
    if (!user_range_ok((uint64_t)usrc, n, false)) return -MOS_EFAULT;
    return user_memcpy(dst, usrc, n);
}

int copy_to_user(void* udst, const void* src, size_t n) {
    if (!user_range_ok((uint64_t)udst, n, true)) return -MOS_EFAULT;
    return user_memcpy(udst, src, n);
}

int64_t strncpy_from_user(char* dst, const char* usrc, size_t max) {
    uint64_t a = (uint64_t)usrc;
    for (size_t i = 0; i < max; i++) {
        if ((i == 0 || ((a + i) & (mm::PAGE_SIZE - 1)) == 0) && !user_range_ok(a + i, 1, false)) return -MOS_EFAULT;
        if (user_memcpy(&dst[i], &usrc[i], 1) < 0) return -MOS_EFAULT;
        if (!dst[i]) return (int64_t)i;
    }
    return -MOS_ENAMETOOLONG;
}

int user_read_u32(const volatile uint32_t* p, uint32_t* out) {
    arch::user_access_begin();
    uint64_t bad = arch::arch_load_user_u32(p, out);
    arch::user_access_end();
    return bad ? -MOS_EFAULT : 0;
}

} // namespace sys
