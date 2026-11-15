#include "syscall/uaccess.h"
#include "proc/process.h"
#include "mm/mm.h"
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
        if (write && !(fl & mm::PTE_WRITE) && !((fl & mm::PTE_COW) && mm::cow_fault(p->as, pg))) return false;
    }
    return true;
}

int copy_from_user(void* dst, const void* usrc, size_t n) {
    if (!user_range_ok((uint64_t)usrc, n, false)) return -MOS_EFAULT;
    memcpy(dst, usrc, n);
    return 0;
}

int copy_to_user(void* udst, const void* src, size_t n) {
    if (!user_range_ok((uint64_t)udst, n, true)) return -MOS_EFAULT;
    memcpy(udst, src, n);
    return 0;
}

int64_t strncpy_from_user(char* dst, const char* usrc, size_t max) {
    uint64_t a = (uint64_t)usrc;
    for (size_t i = 0; i < max; i++) {
        if ((i == 0 || ((a + i) & (mm::PAGE_SIZE - 1)) == 0) && !user_range_ok(a + i, 1, false)) return -MOS_EFAULT;
        dst[i] = usrc[i];
        if (!dst[i]) return (int64_t)i;
    }
    return -MOS_ENAMETOOLONG;
}

} // namespace sys
