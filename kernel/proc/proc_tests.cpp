// Process tests shared by every platform: address-space layout randomisation.
#include "core/ktest.h"
#include "core/log.h"
#include "mm/mm.h"
#include "proc/process.h"
#include "mos_common.h"

// Four runs of /bin/echo get four different stacks, mmap bases and program images.
KTEST("late", aslr_layouts_differ) {
    if (!proc::g_aslr) return true;
    uint64_t stacks[4], mmaps[4], tstacks[4], images[4];
    int pids[4];
    for (int i = 0; i < 4; i++) {
        const char* argv[] = {"true", nullptr};
        proc::SpawnArgs a{};
        a.argv = argv;
        pids[i] = proc::spawn_path("/bin/echo", a);
        KEXPECT(pids[i] > 0);
        proc::Process* p = proc::find(pids[i]); // stays allocated until we wait for it
        KEXPECT(p);
        stacks[i] = p->stack_top;
        mmaps[i] = p->mmap_next;
        tstacks[i] = p->thread_stack_next;
        images[i] = p->image_bias;          // /bin/echo is a static PIE: linked at 0
    }
    for (int i = 0; i < 4; i++) {
        int st;
        proc::wait(pids[i], &st, 0);
    }
    int distinct = 0;
    for (int i = 0; i < 4; i++) {
        KEXPECT(stacks[i] % mm::PAGE_SIZE == 0 && stacks[i] <= proc::USER_STACK_TOP &&
                stacks[i] > proc::USER_STACK_TOP - proc::ASLR_STACK_PAGES * mm::PAGE_SIZE);
        KEXPECT(mmaps[i] >= proc::USER_MMAP_BASE && mmaps[i] < proc::USER_THREAD_STACKS);
        KEXPECT(tstacks[i] >= proc::USER_THREAD_STACKS && tstacks[i] < proc::USER_STACK_TOP - proc::USER_STACK_SIZE -
                                                              proc::ASLR_STACK_PAGES * mm::PAGE_SIZE);
        KEXPECT(images[i] % mm::PAGE_SIZE == 0 && images[i] >= proc::USER_IMAGE_BASE &&
                images[i] < proc::USER_IMAGE_BASE + proc::ASLR_IMAGE_PAGES * mm::PAGE_SIZE);
        bool unique = true;
        for (int j = 0; j < i; j++)
            unique &= stacks[j] != stacks[i] && mmaps[j] != mmaps[i] && images[j] != images[i];
        distinct += unique;
    }
    kern::kprintf("  stack tops %lx %lx %lx %lx\n", stacks[0], stacks[1], stacks[2], stacks[3]);
    kern::kprintf("  image bases %lx %lx %lx %lx\n", images[0], images[1], images[2], images[3]);
    KEXPECT(distinct == 4);
    return true;
}
