// ARMv7-A entry: Linux zImage header, HYP -> SVC, LPAE boot page tables, MMU on, then
// arm_start(dtb_phys) at the kernel's virtual address. Runs with the MMU off at whatever
// physical address the loader chose (4 KiB aligned, in the first 3 GiB): every reference
// before the MMU is on is PC-relative (r8 = physical - link address).
//
// Boot tables (see vmm.cpp for the final ones): boot_root has 4 level-1 entries; TTBR0 uses
// [0..1] (0-2 GiB) and TTBR1 = boot_root + 16 uses [2..3] (2-4 GiB).
//   [2]  direct map: the GiB holding the image, as one 1 GiB block (g_direct_phys)
//   [3]  boot_l2_k: the image at KERNEL_VMA in 4 KiB pages (L2 slots 384..391), the early
//        console block (slot 511) and the boot-info scratch block (slot 510)
//   [pa >> 30] identity block for the image's GiB when it lies below 2 GiB, so the MMU can be
//        switched on under our feet (at 2-3 GiB the direct map is the identity).
//
// Without LPAE (the Krait of the Sony LT29i; ID_MMFR0.VMSA < 5) the same layout is built in the
// short-descriptor format instead (g_short_pt = 1): boot_l1_sd holds 1 MiB sections for the
// direct map and the identity GiB, and boot_l2_sd the image in 4 KiB pages (L1 0xF00..0xF0F).
// TTBCR.N = 1 splits it the same way: TTBR0 below 2 GiB, TTBR1 above. ARMV7_FORCE_SHORT_PT
// (make SHORT_PT=1) selects it on an LPAE CPU, to test it on QEMU.
    .syntax unified
    .arm
    .arch armv7-a
    .arch_extension virt
    .arch_extension sec
    .fpu neon

#define KERNEL_VMA      0xF0000000
#define BLOCK_NORMAL    0x701   // AF | SH inner | AttrIndx 0 | block
#define PAGE_NORMAL     0x703
#define DESC_TABLE      0x3
#define MAIR0_VALUE     0x004404FF  // 0: normal WB RW-alloc, 1: device nGnRE, 2: normal NC
// EAE | SH1 inner | ORGN1/IRGN1 WB WA | T1SZ 1 | SH0 inner | ORGN0/IRGN0 WB WA | T0SZ 1
#define TTBCR_VALUE     0xB5013501
#define PSR_SVC_MASKED  0x1D3       // SVC mode, A, I and F masked
// short descriptors (TEX remap off, SCTLR.AFE = 1 so AP[0] is the access flag)
#define SD_SECT_NORMAL  0x1140E     // S | AP[0] | TEX 001 | C | B | section
#define SD_PAGE_NORMAL  0x45E       // S | AP[0] | TEX 001 | C | B | small page
#define SD_TTB_FLAGS    0x6A        // IRGN WBWA | S | NOS | RGN WBWA

    .section .text.entry, "ax"
    .globl _start
_start:
    .rept 8
    mov     r0, r0
    .endr
    b       primary_entry
    .word   0x016F2818              // zImage magic
    .word   0                       // load address: position independent
    .word   __zimage_size           // end of the image (file size)
    .word   0x04030201              // little endian

primary_entry:
    cpsid   aif
    mov     r9, r2                  // DTB physical address
    bl      hyp_to_svc
    mrc     p15, 0, r0, c0, c0, 5   // MPIDR: only CPU 0 boots, PSCI starts the others
    ands    r0, r0, #0xFF
    bne     park
    bl      cpu_basic_setup
    adr     r0, 1f
    ldr     r1, =1f
    sub     r8, r0, r1              // physical - link
1:  add     r10, r8, #KERNEL_VMA    // physical base of the image
    lsr     r0, r10, #30
    cmp     r0, #3
    beq     park                    // the image must lie below 3 GiB
    // .bss
    ldr     r0, =__bss_start
    ldr     r1, =__bss_end
    add     r0, r0, r8
    add     r1, r1, r8
    mov     r2, #0
    mov     r3, #0
2:  strd    r2, r3, [r0], #8
    cmp     r0, r1
    blo     2b
    ldr     r0, =g_kernel_phys
    add     r0, r0, r8
    str     r10, [r0]               // low word (the high word stays 0)
    and     r11, r10, #0xC0000000   // the GiB holding the image
    ldr     r0, =g_direct_phys
    add     r0, r0, r8
    str     r11, [r0]
#ifdef ARMV7_FORCE_SHORT_PT
    mov     r0, #0
#else
    mrc     p15, 0, r0, c0, c1, 4   // ID_MMFR0: VMSA support 5 = LPAE
    and     r0, r0, #0xF
#endif
    cmp     r0, #5
    bhs     long_tables
    ldr     r1, =g_short_pt
    add     r1, r1, r8
    mov     r0, #1
    str     r0, [r1]
    ldr     r0, =__kernel_end
    ldr     r1, =__kernel_start
    sub     r3, r0, r1              // image size
    bl      short_tables
    b       tables_done
long_tables:
    // boot_root
    ldr     r4, =boot_root
    add     r4, r4, r8
    ldr     r5, =BLOCK_NORMAL
    orr     r0, r11, r5
    str     r0, [r4, #16]           // [2]: direct map
    lsr     r1, r10, #30
    cmp     r1, #2
    strlo   r0, [r4, r1, lsl #3]    // identity map below 2 GiB
    ldr     r6, =boot_l2_k
    add     r6, r6, r8
    orr     r0, r6, #DESC_TABLE
    str     r0, [r4, #24]           // [3]: kernel L2
    ldr     r7, =boot_l3_k
    add     r7, r7, r8
    mov     r2, #0
3:  add     r0, r7, r2, lsl #12
    orr     r0, r0, #DESC_TABLE
    add     r1, r2, #384
    str     r0, [r6, r1, lsl #3]
    add     r2, r2, #1
    cmp     r2, #8
    blo     3b
    ldr     r0, =__kernel_end
    ldr     r1, =__kernel_start
    sub     r3, r0, r1              // image size incl. .bss (<= 16 MiB: kernel.ld)
    ldr     r5, =PAGE_NORMAL
    mov     r2, #0
4:  add     r0, r10, r2
    orr     r0, r0, r5
    str     r0, [r7, r2, lsr #9]    // L3 entry (offset / 4096) * 8
    add     r2, r2, #0x1000
    cmp     r2, r3
    blo     4b
    add     r5, r4, #16             // TTBR1 (r4: TTBR0)
tables_done:
    // The tables were written with the caches off: no stale line may shadow them.
    ldr     r0, =boot_tables_start
    ldr     r1, =boot_tables_end
    add     r0, r0, r8
    add     r1, r1, r8
5:  mcr     p15, 0, r0, c7, c14, 1  // DCCIMVAC
    add     r0, r0, #64
    cmp     r0, r1
    blo     5b
    dsb     sy
    mov     r0, r4
    mov     r1, r5
    bl      mmu_enable
    ldr     pc, =virt_entry

// Short-descriptor boot tables (r10 = image physical base, r11 = its GiB, r3 = image size,
// r8 = physical - link). Returns r4 = r5 = boot_l1_sd with the walk attributes (TTBR0, TTBR1).
// Clobbers r0-r6.
short_tables:
    ldr     r4, =boot_l1_sd
    add     r4, r4, r8
    ldr     r5, =SD_SECT_NORMAL
    lsr     r6, r11, #30
    mov     r2, #0
1:  add     r0, r11, r2, lsl #20
    orr     r0, r0, r5
    add     r1, r2, #2048
    str     r0, [r4, r1, lsl #2]    // direct map: L1 2048..3071
    cmp     r6, #2
    addlo   r1, r2, r11, lsr #20
    strlo   r0, [r4, r1, lsl #2]    // identity map below 2 GiB
    add     r2, r2, #1
    cmp     r2, #1024
    blo     1b
    ldr     r6, =boot_l2_sd
    add     r6, r6, r8
    mov     r2, #0
2:  add     r0, r6, r2, lsl #10
    orr     r0, r0, #1              // coarse page table
    add     r1, r2, #0xF00
    str     r0, [r4, r1, lsl #2]
    add     r2, r2, #1
    cmp     r2, #16
    blo     2b
    ldr     r5, =SD_PAGE_NORMAL
    mov     r2, #0
3:  add     r0, r10, r2
    orr     r0, r0, r5
    str     r0, [r6, r2, lsr #10]   // the 16 tables are contiguous: entry (offset / 4096) * 4
    add     r2, r2, #0x1000
    cmp     r2, r3
    blo     3b
    orr     r4, r4, #SD_TTB_FLAGS
    mov     r5, r4
    bx      lr

virt_entry:
    ldr     sp, =boot_stack_top
    ldr     r0, =exception_vectors
    mcr     p15, 0, r0, c12, c0, 0  // VBAR
    isb
    mov     r11, #0
    mov     r0, r9                  // arm_start(uint64_t dtb_phys)
    mov     r1, #0
    bl      arm_start
park:
    wfe
    b       park

// Leave HYP mode (virtualization extensions, entered by some loaders) for SVC; returns to
// the caller in SVC mode with interrupts masked. Other modes (Sony's s1boot enters in System
// mode) switch to SVC directly: the exception entry builds its frame on the SVC stack.
// Clobbers r12 (lr is banked, so the return address goes through r12).
hyp_to_svc:
    mrs     r12, cpsr
    and     r12, r12, #0x1F
    cmp     r12, #0x1A
    beq     1f
    mov     r12, lr
    cpsid   aif, #0x13
    bx      r12
1:
    mov     r12, #0
    mcr     p15, 4, r12, c1, c1, 0  // HCR: no traps, stage 2 off
    mcr     p15, 4, r12, c1, c1, 3  // HSTR
    ldr     r12, =0x33FF
    mcr     p15, 4, r12, c1, c1, 2  // HCPTR: no FP traps
    mrc     p15, 4, r12, c14, c1, 0
    orr     r12, r12, #3
    mcr     p15, 4, r12, c14, c1, 0 // CNTHCTL: PL1 may use the physical counter and timer
    mov     r12, #0
    mcrr    p15, 4, r12, r12, c14   // CNTVOFF = 0
    mrc     p15, 0, r12, c0, c0, 0
    mcr     p15, 4, r12, c0, c0, 0  // VPIDR
    mrc     p15, 0, r12, c0, c0, 5
    mcr     p15, 4, r12, c0, c0, 5  // VMPIDR
    mov     r12, #PSR_SVC_MASKED
    msr     spsr_hyp, r12
    msr     elr_hyp, lr
    eret

// SCTLR with the MMU and caches off, branch predictor and VFP/NEON on. Clobbers r0.
cpu_basic_setup:
    mrc     p15, 0, r0, c1, c0, 0
    bic     r0, r0, #(1 << 0) | (1 << 1) | (1 << 2)   // M, A, C
    bic     r0, r0, #(1 << 12) | (1 << 13)            // I, V (vectors at VBAR)
    bic     r0, r0, #(1 << 28) | (1 << 29) | (1 << 30) // TRE, AFE, TE (ARM exceptions)
    bic     r0, r0, #(1 << 25)                         // EE: little-endian exceptions
    orr     r0, r0, #(1 << 11)                         // Z: branch prediction
    mcr     p15, 0, r0, c1, c0, 0
    isb
    mrc     p15, 0, r0, c1, c0, 2   // CPACR: cp10, cp11 full access
    orr     r0, r0, #(0xF << 20)
    mcr     p15, 0, r0, c1, c0, 2
    isb
    mov     r0, #(1 << 30)          // FPEXC.EN
    vmsr    fpexc, r0
    bx      lr

// r0 = TTBR0, r1 = TTBR1 (physical), r8 = physical - link. Clobbers r0-r3.
mmu_enable:
    ldr     r2, =g_short_pt
    add     r2, r2, r8
    ldr     r2, [r2]
    cmp     r2, #0
    beq     1f
    ldr     r2, =0x55555555
    mcr     p15, 0, r2, c3, c0, 0   // DACR: every domain a client
    mov     r2, #1
    mcr     p15, 0, r2, c2, c0, 2   // TTBCR: N = 1, short descriptors
    mcr     p15, 0, r0, c2, c0, 0   // TTBR0
    mcr     p15, 0, r1, c2, c0, 1   // TTBR1
    mov     r3, #0
    mcr     p15, 0, r3, c13, c0, 1  // CONTEXTIDR: ASID 0
    mrc     p15, 0, r2, c1, c0, 0
    orr     r2, r2, #(1 << 29)      // AFE: AP[0] is the access flag
    mcr     p15, 0, r2, c1, c0, 0
    b       2f
1:  ldr     r2, =MAIR0_VALUE
    mcr     p15, 0, r2, c10, c2, 0  // MAIR0
    mov     r2, #0
    mcr     p15, 0, r2, c10, c2, 1  // MAIR1
    ldr     r2, =TTBCR_VALUE
    mcr     p15, 0, r2, c2, c0, 2   // TTBCR
    mov     r3, #0
    mcrr    p15, 0, r0, r3, c2      // TTBR0 (ASID 0)
    mcrr    p15, 1, r1, r3, c2      // TTBR1
2:  isb
    mcr     p15, 0, r3, c8, c7, 0   // TLBIALL
    mcr     p15, 0, r3, c7, c5, 0   // ICIALLU
    mcr     p15, 0, r3, c7, c5, 6   // BPIALL
    dsb     sy
    isb
    mrc     p15, 0, r2, c1, c0, 0
    orr     r2, r2, #(1 << 0) | (1 << 2)    // M, C
    orr     r2, r2, #(1 << 12)              // I
    mcr     p15, 0, r2, c1, c0, 0
    isb
    mcr     p15, 0, r3, c7, c5, 0   // ICIALLU
    dsb     sy
    isb
    bx      lr

// The LT29i's second core, started by the secure monitor (MMU off, r0 not set): the CPU index
// is the MPIDR's core number.
    .globl lt29i_secondary_entry
lt29i_secondary_entry:
    adr     r1, 3f
    ldr     r2, =3f
    sub     r1, r1, r2              // physical - link
    ldr     r2, =g_cpu_start_step
    add     r2, r2, r1
    mov     r3, #1
    str     r3, [r2]                // step 1: the core runs (MMU off)
    dsb     sy
3:  mrc     p15, 0, r0, c0, c0, 5
    and     r0, r0, #15

// Secondary CPUs (PSCI CPU_ON entry: MMU off, r0 = CPU index).
    .globl secondary_entry
secondary_entry:
    cpsid   aif
    mov     r9, r0
    bl      hyp_to_svc
    bl      cpu_basic_setup
    adr     r0, 1f
    ldr     r1, =1f
    sub     r8, r0, r1
1:  ldr     r0, =boot_root
    ldr     r1, =g_short_pt
    add     r1, r1, r8
    ldr     r1, [r1]
    cmp     r1, #0
    ldrne   r0, =boot_l1_sd + SD_TTB_FLAGS
    add     r0, r0, r8              // TTBR0: the boot tables' identity map
    ldr     r1, =g_secondary_ttbr1
    add     r1, r1, r8
    ldr     r1, [r1]                // TTBR1: the kernel tables (vmm.cpp)
    ldr     r2, =g_short_pt
    add     r2, r2, r8
    ldr     r2, [r2]
    cmp     r2, #0
    movne   r1, r0                  // short descriptors: the boot tables in both halves, as the
                                    // boot CPU had (RAM above 2 GiB is reached by their direct map)
    bl      mmu_enable
    ldr     pc, =secondary_virt
secondary_virt:
    ldr     r0, =g_cpu_start_step
    mov     r1, #2
    str     r1, [r0]                // step 2: the MMU is on
    ldr     r0, =g_short_pt
    ldr     r0, [r0]
    cmp     r0, #0
    beq     4f
    ldr     r1, =g_secondary_ttbr1
    ldr     r1, [r1]
    mcr     p15, 0, r1, c2, c0, 1   // TTBR1: now the kernel tables
    isb
    mov     r0, #0
    mcr     p15, 0, r0, c8, c7, 0   // TLBIALL
    dsb     sy
    isb
4:
    ldr     r0, =g_secondary_stack
    ldr     sp, [r0]
    ldr     r0, =exception_vectors
    mcr     p15, 0, r0, c12, c0, 0
    isb
    mov     r11, #0
    mov     r0, r9
    bl      arm_secondary_main
    b       park

    .ltorg

    .data
    .balign 8
    .globl g_secondary_ttbr1, g_secondary_stack, g_secondary_idx, g_short_pt
g_short_pt:        .word 0, 0          // 1: no LPAE, short-descriptor tables (vmm.cpp)
g_secondary_ttbr1: .quad 0
g_secondary_stack: .quad 0
g_secondary_idx:   .quad 0
    .globl g_cpu_start_step
g_cpu_start_step:  .word 0, 0         // how far a starting CPU got (a bring-up aid)

    .bss
    .balign 4096
boot_tables_start:
    .globl boot_root
boot_root:  .space 4096
    .globl boot_l2_k
boot_l2_k:  .space 4096
boot_l3_k:  .space 8 * 4096
    .balign 16384
    .globl boot_l1_sd
boot_l1_sd: .space 16384
boot_l2_sd: .space 16 * 1024
boot_tables_end:
    .balign 16
    .globl boot_stack_top
boot_stack: .space 16384
boot_stack_top:
