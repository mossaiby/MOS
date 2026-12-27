// KASLR for the kernel's dynamic areas: the heap, the device (MMIO) mappings and the kernel
// stacks each start at a random 2 MiB-aligned offset inside their window, chosen at boot.
// The kernel image's own slide is chosen by the entry code; when it is off (slide 0) the areas
// stay at their window bases too, so a non-randomized boot is fully repeatable.
#include "mm/mm.h"
#include "core/log.h"
#include "core/random.h"

namespace mm {

uint64_t g_heap_base = KERNEL_HEAP_BASE;
uint64_t g_mmio_base = KERNEL_MMIO_BASE;
uint64_t g_stacks_base = KERNEL_STACKS_BASE;

static uint64_t random_offset(uint64_t window) {
    return kern::random64() % (window / REGION_ALIGN) * REGION_ALIGN;
}

void kaslr_regions_init() {
    if (!g_kernel_slide) return;
    g_heap_base = KERNEL_HEAP_BASE + random_offset(HEAP_SLIDE_WINDOW);
    g_mmio_base = KERNEL_MMIO_BASE + random_offset(MMIO_SLIDE_WINDOW);
    g_stacks_base = KERNEL_STACKS_BASE + random_offset(STACKS_SLIDE_WINDOW);
    LOG("kaslr", "heap at %lx, mmio at %lx, stacks at %lx", g_heap_base, g_mmio_base, g_stacks_base);
}

} // namespace mm
