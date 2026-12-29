// LT29i probe entry. The bootloader enters a Linux zImage at its load address in SVC mode,
// r0 = 0, r1 = machine type, r2 = ATAG list (or device tree), and should leave the MMU and data
// cache off; in case it does not, they are switched off here before any device is touched.
// The header matches a zImage (magic at +0x24) in case the bootloader checks it.
    .syntax unified
    .arm
    .section .text.start, "ax"
    .globl _start
_start:
    .rept 8
    mov     r0, r0
    .endr
    b       1f
    .word   0x016F2818              // zImage magic
    .word   _start                  // load address
    .word   _end                    // end of the image
1:  cpsid   aif
    mov     r8, r0                  // keep the boot registers out of the cache code's way
    mov     r9, r1
    mov     r10, r2
    mrc     p15, 0, r7, c1, c0, 0   // SCTLR at entry
    tst     r7, #5                  // MMU (M) or data cache (C) on? then write the cache
#ifndef TEST_FLUSH                  // the QEMU test runs the cache code with the MMU off
    beq     4f                      // back and switch both off, as Linux's head.S does
#endif
    bl      dcache_flush_all        // (the bootloader maps RAM one to one, VA = PA)
    bic     r0, r7, #5
    mcr     p15, 0, r0, c1, c0, 0
    isb
    mov     r0, #0
    mcr     p15, 0, r0, c7, c5, 0   // invalidate the instruction cache,
    mcr     p15, 0, r0, c8, c7, 0   // the TLBs
    mcr     p15, 0, r0, c7, c5, 6   // and the branch predictor
    dsb
    isb
4:  ldr     r0, =vectors            // any exception from here on restarts the phone
    mcr     p15, 0, r0, c12, c0, 0
    mrc     p15, 0, r0, c1, c0, 0
    bic     r0, r0, #(1 << 13)      // vectors at VBAR, not 0xffff0000
    mcr     p15, 0, r0, c1, c0, 0
    isb
    ldr     r4, =__bss_start        // the bootloader loads only the file: clear .bss
    ldr     r5, =__bss_end
    mov     r6, #0
3:  cmp     r4, r5
    strlo   r6, [r4], #4
    blo     3b
    ldr     sp, =stack_top
    ldr     r3, =boot_regs
    stmia   r3, {r8, r9, r10}
    mrs     r0, cpsr
    str     r0, [r3, #12]
    ldr     r3, =entry_sctlr
    str     r7, [r3]
    bl      probe_main
    b       hard_restart

// clean and invalidate every data/unified cache level by set and way (ARM ARM B2.2.7);
// uses r0-r6, r11, r12 only, and no stack
dcache_flush_all:
    mrc     p15, 1, r0, c0, c0, 1   // CLIDR
    ands    r3, r0, #0x07000000
    mov     r3, r3, lsr #23         // level of coherence * 2
    beq     9f
    mov     r12, #0                 // cache level * 2
5:  add     r2, r12, r12, lsr #1
    mov     r1, r0, lsr r2
    and     r1, r1, #7              // this level's cache type
    cmp     r1, #2
    blt     8f                      // no data cache here
    mcr     p15, 2, r12, c0, c0, 0  // CSSELR
    isb
    mrc     p15, 1, r1, c0, c0, 0   // CCSIDR
    and     r2, r1, #7
    add     r2, r2, #4              // log2 of the line length
    ldr     r4, =0x3ff
    ands    r4, r4, r1, lsr #3      // highest way number
    clz     r5, r4                  // way field position
    ldr     r6, =0x7fff
    ands    r6, r6, r1, lsr #13     // highest set number
6:  mov     r1, r4
7:  orr     r11, r12, r1, lsl r5
    orr     r11, r11, r6, lsl r2
    mcr     p15, 0, r11, c7, c14, 2 // DCCISW
    subs    r1, r1, #1
    bge     7b
    subs    r6, r6, #1
    bge     6b
8:  add     r12, r12, #2
    cmp     r3, r12
    bgt     5b
9:  mov     r12, #0
    mcr     p15, 2, r12, c0, c0, 0
    dsb
    isb
    bx      lr

#ifndef KPSS_TMR0
#define KPSS_TMR0 0x0208a000
#endif
#ifndef TLMM
#define TLMM      0x00800000
#endif
// restart without a stack: watchdog 0 bites after 0.4 s (Linux's restart.c); if it does not,
// drop PS_HOLD, which resets or powers off the phone
    .balign 32
vectors:
    .rept   8
    b       hard_restart
    .endr
    .globl  hard_restart
hard_restart:
    cpsid   aif
    ldr     r0, =KPSS_TMR0
    mov     r1, #0
    str     r1, [r0, #0x40]         // WDT0_EN
    mov     r1, #1
    str     r1, [r0, #0x38]         // WDT0_RST
    ldr     r1, =(5 * 0x31f3)
    str     r1, [r0, #0x4c]         // WDT0_BARK_TIME
    ldr     r1, =0x31f3
    str     r1, [r0, #0x5c]         // WDT0_BITE_TIME
    mov     r1, #1
    str     r1, [r0, #0x40]
    dsb
    ldr     r2, =200000000          // a few seconds
5:  subs    r2, r2, #1
    bne     5b
    ldr     r0, =(TLMM + 0x820)     // PSHOLD_CTL_SU
    mov     r1, #0
    str     r1, [r0]
    dsb
6:  wfi
    b       6b

    .bss
    .balign 8
    .space  16384
stack_top:
