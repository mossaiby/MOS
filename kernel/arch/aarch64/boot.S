// AArch64 entry: Linux arm64 Image header, EL2 -> EL1, boot page tables, MMU on, then
// arm_start(dtb_phys) at the kernel's virtual address. Runs with the MMU off at whatever
// physical address the loader chose (4 KiB aligned): every reference before the MMU is on
// is PC-relative.

#define KERNEL_VMA      0xFFFFFFFF80000000
// Block/page descriptors (see vmm.cpp): AttrIndx 0 = normal WB, 1 = device; SH inner; AF.
#define DESC_TABLE      0x3
#define BLOCK_NORMAL    0x0040000000000701  // UXN | AF | SH=11 | idx 0 | block
#define PAGE_NORMAL     0x0040000000000703
#define MAIR_VALUE      0x00000000004404FF  // 0: normal WB RW-alloc, 1: device nGnRE, 2: normal NC
// T0SZ=T1SZ=16 (48-bit), 4K granules, inner/outer WB WA, inner shareable; IPS filled in.
#define TCR_VALUE       0x00000000B5103510
// SCTLR_EL1: RES1 | M | C | I | DZE | UCT | nTWI | nTWE
#define SCTLR_VALUE     0x0000000030D5D805
#define SCTLR_MMU_OFF   0x0000000030D00800
// KASLR slots: a slide of (k+1) * 2 MiB keeps the 8 boot L3 tables (L2 entries k+1..k+8)
// below entry 511, which the early console uses
#define KASLR_SLOTS     502

    .section .text.entry, "ax"
    .globl _start
_start:
    b       primary_entry           // code0
    .long   0                       // code1
    .quad   0x80000                 // text_offset
    .quad   __kernel_size           // image_size, including .bss
    .quad   0xA                     // flags: little endian, 4K pages, anywhere in RAM
    .quad   0, 0, 0
    .ascii  "ARM\x64"               // magic
    .long   0

primary_entry:
    mov     x19, x0                 // DTB physical address (0 if none)
    mrs     x1, mpidr_el1
    and     x1, x1, #0xFFFFFF
    cbnz    x1, park                // only CPU 0 boots; the others are started through PSCI
    bl      el2_to_el1
    mov     x1, #(3 << 20)          // CPACR_EL1.FPEN: no FP/SIMD traps
    msr     cpacr_el1, x1
    isb

    adr     x20, _start             // physical base of the image
    adrp    x1, __bss_start
    adrp    x2, __bss_end
1:  stp     xzr, xzr, [x1], #16
    cmp     x1, x2
    b.lo    1b

    adrp    x1, g_kernel_phys
    add     x1, x1, :lo12:g_kernel_phys
    str     x20, [x1]
    and     x21, x20, #0xFFFFFFFFC0000000   // 1 GiB block holding the image
    mov     x3, #0x40000000
    add     x2, x21, x3
    adrp    x1, g_boot_map_end
    add     x1, x1, :lo12:g_boot_map_end
    str     x2, [x1]

    // KASLR: pick a 2 MiB-aligned slide (x22, 2 MiB..1004 MiB) for the image inside its GiB,
    // then add it to every absolute image address recorded in .kaslr
    // (tools/kaslr_relocs.py). The MMU is still off: the words are written straight to
    // memory, and any stale cache line over them is invalidated afterwards.
    mov     x22, #0
    adrp    x10, __kaslr_start
    add     x10, x10, :lo12:__kaslr_start
    ldr     w11, [x10]
    movz    w12, #0x524B
    movk    w12, #0x434C, lsl #16      // 'KRLC'
    cmp     w11, w12
    b.ne    6f
    mrs     x11, cntpct_el0
    mrs     x12, id_aa64isar0_el1
    lsr     x12, x12, #60               // RNDR
    cbz     x12, 5f
    mrs     x12, s3_3_c2_c4_0           // RNDR (fails with Z set and 0: then just the counter)
    eor     x11, x11, x12
5:  eor     x11, x11, x11, lsr #29
    ldr     x12, =0x9E3779B97F4A7C15
    mul     x11, x11, x12
    lsr     x11, x11, #32
    mov     x12, #KASLR_SLOTS
    udiv    x13, x11, x12
    msub    x11, x13, x12, x11          // k = hash mod slots
    add     x11, x11, #1                // never 0: the slide always moves the image
    lsl     x22, x11, #21
    ldr     w11, [x10, #4]              // 64-bit words
    add     x12, x10, #16
    cbz     w11, 8f
7:  ldr     w13, [x12], #4
    add     x13, x20, x13
    ldr     x14, [x13]
    add     x14, x14, x22
    str     x14, [x13]
    dc      ivac, x13
    subs    w11, w11, #1
    b.ne    7b
8:  dsb     sy
    adrp    x1, g_kernel_slide
    add     x1, x1, :lo12:g_kernel_slide
    str     x22, [x1]
    dc      ivac, x1
    dsb     sy
6:

    // Identity map of that GiB (TTBR0) so the MMU can be switched on under our feet.
    adrp    x1, boot_l0_id
    adrp    x2, boot_l1_id
    lsr     x3, x20, #39
    orr     x4, x2, #DESC_TABLE
    str     x4, [x1, x3, lsl #3]
    lsr     x3, x20, #30
    and     x3, x3, #0x1FF
    ldr     x5, =BLOCK_NORMAL
    orr     x4, x21, x5
    str     x4, [x2, x3, lsl #3]

    // Kernel half (TTBR1): direct map of the same GiB at DIRECT_MAP_BASE (L0 slot 256) ...
    adrp    x1, boot_l0_k
    adrp    x2, boot_l1_dm
    orr     x4, x2, #DESC_TABLE
    str     x4, [x1, #256 * 8]
    lsr     x3, x21, #30
    and     x3, x3, #0x1FF
    orr     x4, x21, x5
    str     x4, [x2, x3, lsl #3]
    // ... and the image at KERNEL_VMA + slide (L0 511, L1 510, L2 slide/2MiB) in 4 KiB pages:
    // 8 L3 tables = 16 MiB.
    adrp    x2, boot_l1_k
    orr     x4, x2, #DESC_TABLE
    str     x4, [x1, #511 * 8]
    adrp    x3, boot_l2_k
    orr     x4, x3, #DESC_TABLE
    str     x4, [x2, #510 * 8]
    add     x3, x3, x22, lsr #18    // first L2 entry: slide / 2 MiB
    adrp    x6, boot_l3_k
    mov     x7, #0
2:  add     x4, x6, x7, lsl #12
    orr     x4, x4, #DESC_TABLE
    str     x4, [x3, x7, lsl #3]
    add     x7, x7, #1
    cmp     x7, #8
    b.lo    2b
    adrp    x8, __kernel_end
    sub     x8, x8, x20             // image size incl. .bss
    mov     x9, #0x1000000
    cmp     x8, x9
    b.hi    park                    // too big for the boot tables
    ldr     x5, =PAGE_NORMAL
    mov     x7, #0                  // offset into the image
3:  add     x4, x20, x7
    orr     x4, x4, x5
    lsr     x9, x7, #12
    str     x4, [x6, x9, lsl #3]
    add     x7, x7, #0x1000
    cmp     x7, x8
    b.lo    3b

    // The tables were written with the caches off: make sure no stale lines shadow them.
    adrp    x1, boot_tables_start
    adrp    x2, boot_tables_end
4:  dc      civac, x1
    add     x1, x1, #64
    cmp     x1, x2
    b.lo    4b
    dsb     sy

    bl      mmu_setup
    adrp    x1, boot_l0_id
    msr     ttbr0_el1, x1
    adrp    x1, boot_l0_k
    msr     ttbr1_el1, x1
    bl      mmu_enable
    ldr     x1, =virt_entry
    br      x1

virt_entry:
    ldr     x1, =boot_stack_top
    mov     sp, x1
    mov     x29, #0
    ldr     x1, =exception_vectors
    msr     vbar_el1, x1
    msr     oslar_el1, xzr      // unlock the debug registers: software step for ptrace
    msr     osdlr_el1, xzr
    isb
    mov     x0, x19
    bl      arm_start
park:
    wfe
    b       park

// MAIR, TCR (with the CPU's physical address size). Clobbers x1, x2.
mmu_setup:
    ldr     x1, =MAIR_VALUE
    msr     mair_el1, x1
    mrs     x2, id_aa64mmfr0_el1
    and     x2, x2, #7
    cmp     x2, #5
    b.ls    1f
    mov     x2, #5                  // 48 bits is all a 4-level 4K table can hold
1:  ldr     x1, =TCR_VALUE
    orr     x1, x1, x2, lsl #32
    msr     tcr_el1, x1
    isb
    ret

mmu_enable:
    tlbi    vmalle1
    dsb     nsh
    isb
    ldr     x1, =SCTLR_VALUE
    msr     sctlr_el1, x1
    isb
    ic      iallu
    dsb     nsh
    isb
    ret

// Drop from EL3 or EL2 to EL1 (returns to the caller at EL1); no-op at EL1.
el2_to_el1:
    mrs     x1, CurrentEL
    lsr     x1, x1, #2
    cmp     x1, #3
    b.ne    1f
    mov     x1, #0x5B1              // SCR_EL3: RW | HCE | SMD | RES1 | NS
    msr     scr_el3, x1
    msr     cptr_el3, xzr
    mov     x1, #0x3C9              // EL2h, DAIF masked
    msr     spsr_el3, x1
    adr     x1, 1f
    msr     elr_el3, x1
    eret
1:  mrs     x1, CurrentEL
    lsr     x1, x1, #2
    cmp     x1, #2
    b.ne    9f
    mov     x1, #(1 << 31)          // HCR_EL2.RW: EL1 is AArch64
    msr     hcr_el2, x1
    mov     x1, #0x33FF             // CPTR_EL2: no FP traps
    msr     cptr_el2, x1
    msr     hstr_el2, xzr
    mrs     x1, cnthctl_el2
    orr     x1, x1, #3              // EL1 may use the physical counter and timer
    msr     cnthctl_el2, x1
    msr     cntvoff_el2, xzr
    ldr     x1, =SCTLR_MMU_OFF
    msr     sctlr_el1, x1
    mrs     x1, midr_el1
    msr     vpidr_el2, x1
    mrs     x1, mpidr_el1
    msr     vmpidr_el2, x1
    mov     x1, #0x3C5              // EL1h, DAIF masked
    msr     spsr_el2, x1
    msr     elr_el2, x30
    eret
9:  ret

// Spin-table release (Raspberry Pi firmware stub): MMU off, x0 = 0. The CPU index comes
// from g_secondary_idx (CPUs are released one at a time).
    .globl spin_entry
spin_entry:
    adrp    x0, g_secondary_idx
    ldr     x0, [x0, :lo12:g_secondary_idx]
    // fall through
// Secondary CPUs (PSCI CPU_ON entry, MMU off, x0 = CPU index).
    .globl secondary_entry
secondary_entry:
    mov     x19, x0
    bl      el2_to_el1
    mov     x1, #(3 << 20)
    msr     cpacr_el1, x1
    isb
    bl      mmu_setup
    adrp    x1, boot_l0_id
    msr     ttbr0_el1, x1
    adrp    x1, g_secondary_ttbr1
    ldr     x1, [x1, :lo12:g_secondary_ttbr1]
    msr     ttbr1_el1, x1
    bl      mmu_enable
    ldr     x1, =secondary_virt
    br      x1
secondary_virt:
    ldr     x1, =g_secondary_stack
    ldr     x1, [x1]
    mov     sp, x1
    mov     x29, #0
    ldr     x1, =exception_vectors
    msr     vbar_el1, x1
    msr     oslar_el1, xzr      // unlock the debug registers: software step for ptrace
    msr     osdlr_el1, xzr
    isb
    mov     x0, x19
    bl      arm_secondary_main
    b       park

    .ltorg

    .data
    .balign 8
    .globl g_secondary_ttbr1, g_secondary_stack, g_secondary_idx
g_secondary_ttbr1: .quad 0
g_secondary_stack: .quad 0
g_secondary_idx:   .quad 0

    .bss
    .balign 4096
boot_tables_start:
    .globl boot_l0_id
boot_l0_id: .space 4096
boot_l1_id: .space 4096
boot_l0_k:  .space 4096
boot_l1_dm: .space 4096
boot_l1_k:  .space 4096
    .globl boot_l2_k
boot_l2_k:  .space 4096
boot_l3_k:  .space 8 * 4096
boot_tables_end:
    .globl boot_stack_top
boot_stack: .space 16384
boot_stack_top:
