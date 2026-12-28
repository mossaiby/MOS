// Memory management interfaces: physical pages, virtual memory, kernel heap.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "core/spinlock.h"

namespace mm {

constexpr uint64_t PAGE_SIZE = 4096;
#if defined(__arm__)
// ARMv7 (2 GiB user / 2 GiB kernel): the direct map covers 1 GiB of RAM from g_direct_phys (the
// 1 GiB-aligned base of the GiB holding the kernel); RAM outside it is not used.
constexpr uint64_t DIRECT_MAP_BASE = 0x80000000ull;
constexpr uint64_t DIRECT_MAP_SIZE = 0x40000000ull;
constexpr uint64_t KERNEL_HEAP_BASE = 0xC0000000ull;
constexpr uint64_t KERNEL_HEAP_MAX = 0x1C000000ull;          // 448 MiB of VA
constexpr uint64_t KERNEL_MMIO_BASE = 0xDC000000ull;
constexpr uint64_t KERNEL_STACKS_BASE = 0xE4000000ull;
constexpr uint64_t REGION_ALIGN = 0x200000;
constexpr uint64_t HEAP_SLIDE_WINDOW = 0x02000000ull;        // 32 MiB
constexpr uint64_t MMIO_SLIDE_WINDOW = 0x02000000ull;        // 32 MiB (of 128)
constexpr uint64_t STACKS_SLIDE_WINDOW = 0x02000000ull;      // 32 MiB (of 160)
extern uint64_t g_heap_base, g_mmio_base, g_stacks_base;
void kaslr_regions_init(); // before pmm_init
constexpr uint64_t KERNEL_VMA = 0xF0000000ull;
constexpr uint64_t USER_TOP = 0x7FFFF000ull;
extern uint64_t g_direct_phys asm("g_direct_phys");
inline uint64_t direct_map_end_phys() { return g_direct_phys + DIRECT_MAP_SIZE; }
#else
constexpr uint64_t DIRECT_MAP_BASE = 0xFFFF800000000000ull; // all physical memory
constexpr uint64_t KERNEL_HEAP_BASE = 0xFFFFC00000000000ull;
constexpr uint64_t KERNEL_HEAP_MAX = 0x0000004000000000ull; // 256 GiB of VA
constexpr uint64_t KERNEL_MMIO_BASE = 0xFFFFD00000000000ull;
constexpr uint64_t KERNEL_STACKS_BASE = 0xFFFFE00000000000ull;
// KASLR (regions.cpp): the heap, MMIO and stack areas start at random 2 MiB-aligned offsets
// below these sizes from the bases above (each area stays inside its 16 TiB window)
constexpr uint64_t REGION_ALIGN = 0x200000;
constexpr uint64_t HEAP_SLIDE_WINDOW = 0x0000080000000000ull;   // 8 TiB
constexpr uint64_t MMIO_SLIDE_WINDOW = 0x0000040000000000ull;   // 4 TiB
constexpr uint64_t STACKS_SLIDE_WINDOW = 0x0000100000000000ull; // 16 TiB
extern uint64_t g_heap_base, g_mmio_base, g_stacks_base;
void kaslr_regions_init(); // before pmm_init
constexpr uint64_t KERNEL_VMA = 0xFFFFFFFF80000000ull;
constexpr uint64_t USER_TOP = 0x00007FFFFFFFF000ull;
#endif

inline uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
inline uint64_t align_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }

#if defined(__arm__)
template <typename T = void>
inline T* phys_to_virt(uint64_t p) { return reinterpret_cast<T*>((uintptr_t)(p - g_direct_phys + DIRECT_MAP_BASE)); }
inline uint64_t virt_to_phys_direct(const void* v) { return (uintptr_t)v - DIRECT_MAP_BASE + g_direct_phys; }
#else
template <typename T = void>
inline T* phys_to_virt(uint64_t p) { return reinterpret_cast<T*>(p + DIRECT_MAP_BASE); }
inline uint64_t virt_to_phys_direct(const void* v) { return (uint64_t)v - DIRECT_MAP_BASE; }
#endif
// KASLR: how far the running kernel is from its link address (0 if not moved); set by the
// entry code before any C++ runs
extern uint64_t g_kernel_slide asm("g_kernel_slide");
#if defined(__arm__)
// boot.S maps the image at KERNEL_VMA and the direct map before the C++ code starts; no KASLR
extern uint64_t g_kernel_phys asm("g_kernel_phys");    // physical address of KERNEL_VMA
inline uint64_t kernel_virt_to_phys(const void* v) { return (uintptr_t)v - KERNEL_VMA + g_kernel_phys; }
template <typename T = void>
inline T* boot_phys_to_virt(uint64_t p) { return phys_to_virt<T>(p); }
inline uint64_t boot_map_end() { return direct_map_end_phys(); }
#elif defined(__aarch64__)
// The kernel image runs wherever the firmware loaded it; boot.S maps RAM from the 1 GiB-aligned
// base below it into the direct map before the C++ code starts.
extern uint64_t g_kernel_phys asm("g_kernel_phys");    // physical address of KERNEL_VMA
extern uint64_t g_boot_map_end asm("g_boot_map_end");   // physical end of the boot direct map
// KASLR (boot.S): the image runs at KERNEL_VMA + g_kernel_slide
inline uint64_t kernel_virt_to_phys(const void* v) {
    return (uint64_t)v - KERNEL_VMA - g_kernel_slide + g_kernel_phys;
}
template <typename T = void>
inline T* boot_phys_to_virt(uint64_t p) { return reinterpret_cast<T*>(p + DIRECT_MAP_BASE); }
inline uint64_t boot_map_end() { return g_boot_map_end; }
#else
// KASLR (entry.asm): the image runs at KERNEL_VMA + g_kernel_slide (1 GiB or more above), the
// loaders' window below it still maps the first GiB at KERNEL_VMA
inline uint64_t kernel_virt_to_phys(const void* v) {
    uint64_t a = (uint64_t)v - KERNEL_VMA;
    return g_kernel_slide && a >= g_kernel_slide ? a - g_kernel_slide : a;
}
// Before vmm_init, both loaders map the first GiB of physical memory at KERNEL_VMA.
template <typename T = void>
inline T* boot_phys_to_virt(uint64_t p) { return reinterpret_cast<T*>(p + KERNEL_VMA); }
inline uint64_t boot_map_end() { return 0x40000000ull; }
#endif

// ---- physical memory manager (pmm.cpp)
void pmm_init();
uint64_t alloc_page();            // zeroed 4 KiB page, 0 if out of memory
uint64_t alloc_user_page();       // the same for user memory: fails while free frames <= the reserve
uint64_t user_reserve_pages();    // frames user memory leaves to the kernel
void set_user_reserve_pages(uint64_t n); // tests: simulate a small machine
uint64_t alloc_pages(size_t n);   // physically contiguous, zeroed
uint64_t alloc_pages_low(size_t n); // the same below 4 GiB (32-bit DMA, AP start-up)
void pmm_add_region(uint64_t phys, uint64_t len); // hand reserved RAM that is no longer needed to the allocator
void free_page(uint64_t phys);      // drops one owner of a shared frame
bool page_ref(uint64_t phys);       // add an owner (copy-on-write sharing); false if not possible
uint32_t page_owners(uint64_t phys);
void free_pages(uint64_t phys, size_t n);
uint64_t total_pages();
uint64_t free_page_count();
uint64_t max_phys_addr();

// ---- virtual memory (vmm.cpp)
enum PageFlags : uint64_t {
    PTE_PRESENT = 1ull << 0,
    PTE_WRITE = 1ull << 1,
    PTE_USER = 1ull << 2,
    PTE_PWT = 1ull << 3,
    PTE_PCD = 1ull << 4,
    PTE_WC = PTE_PWT,            // PAT entry 1, programmed as write-combining by cpu_setup
    PTE_ACCESSED = 1ull << 5,
    PTE_DIRTY = 1ull << 6,
    PTE_HUGE = 1ull << 7,
    PTE_GLOBAL = 1ull << 8,
    PTE_COW = 1ull << 9,   // software: copy-on-write (read-only until the first write)
    PTE_SHARED = 1ull << 10, // software: frame not owned by this space (not copied or freed)
    PTE_PCACHE = 1ull << 11, // software: a shared frame with one owner per mapping (page cache,
                             // shared anonymous memory): shared by fork, never copy-on-write
    PTE_NX = 1ull << 63,
};
constexpr uint64_t PTE_ADDR_MASK = 0x000FFFFFFFFFF000ull;

struct AddressSpace {
    uint64_t pml4_phys;
    kern::IrqSpinlock lock;  // user-half page tables (the threads of a process share them)
};

void vmm_init();                       // build kernel page tables and switch to them
AddressSpace* kernel_space();
AddressSpace* create_address_space();  // new user space sharing the kernel half
void destroy_address_space(AddressSpace* as); // frees user pages + tables
bool map_page(AddressSpace* as, uint64_t va, uint64_t pa, uint64_t flags);
uint64_t unmap_page(AddressSpace* as, uint64_t va); // returns phys or 0
// Diagnostics: the PML4E, PDPTE, PDE and PTE for va (stops at a non-present or huge entry).
int walk_entries(AddressSpace* as, uint64_t va, uint64_t out[4]);
uint64_t translate(AddressSpace* as, uint64_t va, uint64_t* flags_out = nullptr);
// Allocate+map zeroed pages for [va, va+len) in a user space.
bool map_user_range(AddressSpace* as, uint64_t va, uint64_t len, uint64_t flags);
// With remote_flush, the TLBs of all CPUs are flushed before any frame is freed (the space
// may be live on other CPUs: a process with several threads). Needs interrupts enabled.
void unmap_user_range(AddressSpace* as, uint64_t va, uint64_t len, bool free_frames, bool remote_flush = false);
void switch_space(AddressSpace* as);
// Map physical MMIO into kernel VA (uncached). Returns kernel virtual address.
void* map_mmio(uint64_t phys, uint64_t len);
// Framebuffer: write-combining when the PAT is available (PAT entry 1 = WC), else uncached.
void* map_framebuffer(uint64_t phys, uint64_t len);
uint64_t framebuffer_cache_bits();  // PTE cache bits for framebuffer mappings (also user ones)
// Copy-on-write clone of a user address space (fork). Writable pages become read-only +
// PTE_COW in both spaces and share their frame; PTE_SHARED mappings are not inherited;
// PTE_PCACHE pages are shared as they are (one more owner).
// The caller must flush the source's TLB entries (its CPU and any CPU running its threads).
AddressSpace* clone_address_space(AddressSpace* src);
// Resolve a write fault on a PTE_COW page. Returns false if va is not a COW page.
// With old_frame, a frame the fault stopped using is not freed but returned there (0 if none):
// other CPUs may still cache the old entry, so the caller flushes their TLBs and then frees it.
bool cow_fault(AddressSpace* as, uint64_t va, uint64_t* old_frame = nullptr);
// Give the page at va a frame of its own (ptrace writes into code shared after fork), keeping
// its permissions. *old_frame: the frame given up (0 if the page owned its frame already); the
// caller flushes all TLBs and then frees it. False: not mapped, a PTE_SHARED page, no memory.
bool unshare_page(AddressSpace* as, uint64_t va, uint64_t* old_frame);

// Present user pages that this space owns (PTE_SHARED excluded; copy-on-write frames count
// in every space that maps them, like Linux's RSS).
uint64_t count_user_pages(AddressSpace* as);
// Visit each present user page in address order (under the space's lock: the callback must not
// sleep or allocate).
void walk_user_pages(AddressSpace* as, void (*fn)(void* ctx, uint64_t va, uint64_t pte), void* ctx);
// Clear the dirty bit of the page at va; returns whether it was set (*pa = its frame).
// The caller flushes other CPUs' TLBs when the space may be live there.
bool test_and_clear_dirty(AddressSpace* as, uint64_t va, uint64_t* pa);
// Whether the page at va is present and dirty, leaving the bit as it is.
bool is_dirty(AddressSpace* as, uint64_t va, uint64_t* pa);
// Mark the present, writable page at va dirty again (writing it back failed), so a later
// write-back retries it. Needs no TLB flush.
void set_dirty(AddressSpace* as, uint64_t va);
// Map frame pa at user va unless a page is there already (demand paging: two threads may
// fault on the same page). 1: mapped; 0: a page was present (pa is the caller's); -1: no
// memory for a page table.
int map_user_page_new(AddressSpace* as, uint64_t va, uint64_t pa, uint64_t flags);
// mprotect: set the access of the present pages of [va, va+len). Without access (PROT_NONE)
// a page loses PTE_USER: user mode cannot touch it. Write access stays only on a page that had
// it; a page without it becomes copy-on-write, so its first write faults and the fault handler
// decides (the region's protection). The caller flushes other CPUs' TLBs.
void protect_user_range(AddressSpace* as, uint64_t va, uint64_t len, bool access, bool write, bool exec);
inline uint64_t protect_entry(uint64_t e, bool access, bool write, bool exec) {
    if (access) e |= PTE_USER;
    else e &= ~PTE_USER, write = exec = false;
    if (e & (PTE_SHARED | PTE_PCACHE)) e = write ? e | PTE_WRITE : e & ~PTE_WRITE;
    else if (!(write && (e & PTE_WRITE))) e = (e & ~PTE_WRITE) | PTE_COW;
    return exec ? e & ~PTE_NX : e | PTE_NX;
}

// ---- swap (proc/swap.cpp; the arch vmm keeps the entries)
// A swapped-out user page leaves a non-present entry: PTE_SWAP, the slot number in the address
// bits and the page's USER/WRITE/NX/COW flags. Unmapping or destroying the space drops the
// slot's reference (swap_put), fork shares it (swap_dup).
constexpr uint64_t PTE_SWAP = 1ull << 52;
constexpr uint64_t SWAP_KEEP = PTE_USER | PTE_WRITE | PTE_NX | PTE_COW;
inline bool is_swap_entry(uint64_t e) { return (e & (PTE_PRESENT | PTE_SWAP)) == PTE_SWAP; }
inline uint64_t swap_slot(uint64_t e) { return (e & PTE_ADDR_MASK) >> 12; }
inline uint64_t make_swap_entry(uint64_t slot, uint64_t fl) { return (slot << 12) | PTE_SWAP | (fl & SWAP_KEEP); }
bool swap_dup(uint64_t slot);  // one more entry refers to the slot; false if the count is full
void swap_put(uint64_t slot);  // one entry fewer (callable under page-table locks)
// The entry at user va: a present page's logical entry, a swap entry, or 0.
uint64_t user_entry(AddressSpace* as, uint64_t va);
// Replace the present page at va by make_swap_entry(slot, its flags) if this space alone owns
// it (no PTE_SHARED or PTE_PCACHE, one owner). With age, a recently accessed page only loses
// its accessed bit. 1: done (*pa: the frame, still allocated; *entry: the swap entry);
// 0: not swappable; 2: young. The caller flushes all TLBs before reusing the frame.
int swap_out_page(AddressSpace* as, uint64_t va, uint64_t slot, bool age, uint64_t* pa, uint64_t* entry);
// Put frame pa back at va if the entry there is still `entry`; true if installed.
bool swap_in_page(AddressSpace* as, uint64_t va, uint64_t entry, uint64_t pa);
// Up to max user addresses >= from, in order, whose entry is present (swapped false) or a swap
// entry (swapped true). Returns the count.
int scan_user_entries(AddressSpace* as, uint64_t from, bool swapped, uint64_t* out, int max);

// Kernel stacks with an unmapped guard page below.
uint64_t alloc_kernel_stack(size_t pages, uint64_t* base_out = nullptr); // returns top
void free_kernel_stack(uint64_t base, size_t pages); // interrupts enabled: flushes all TLBs
struct KstackStats {
    uint64_t span;    // bytes of the stack range handed out so far
    uint64_t in_use;  // stacks allocated
    uint64_t cached;  // freed ranges waiting for reuse
    uint64_t reused;  // allocations that reused a freed range
};
KstackStats kstack_stats();

// ---- kernel heap (heap.cpp)
void heap_init();
void* kmalloc(size_t size);
void* kmalloc_aligned(size_t size, size_t align);
void* kcalloc(size_t n, size_t size);
void* krealloc(void* p, size_t size);
void kfree(void* p);
struct HeapStats {
    uint64_t arena_bytes;
    uint64_t used_bytes;
    uint64_t allocations;
    uint64_t live_allocations;
};
HeapStats heap_stats();
bool heap_check(); // walk the heap and verify all block headers

} // namespace mm
