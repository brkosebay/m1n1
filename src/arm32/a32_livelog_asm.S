/* SPDX-License-Identifier: MIT */

/*
 * The second core's way into m1n1 for the live boot log (a32_livelog.c).
 *
 * The PMGR starts a core at physical 0, which aliases the first page of
 * DRAM (linux-a9 platsmp.c; kloader's reset trampoline uses the same alias
 * on the A6). Core 0 fills that page with the vector table below's shape:
 * eight "ldr pc, [pc, #0x18]" and their eight targets, so the reset vector
 * lands in a32_livelog_core1_entry and every other vector in a handler here.
 * Swift has no VBAR, and with SCTLR.V = 0 and the MMU off this page is the
 * core's vector table.
 *
 * The core runs with the MMU and the data cache off (every data access goes
 * to memory, so it shares nothing cached with Linux on core 0) and the
 * instruction cache on. Interrupts stay masked; nothing here ever executes
 * WFI, which on this SoC lets the PMGR power the core down.
 */

#include "a32_livelog.h"

.syntax unified
.arm
.text

.globl a32_livelog_core1_entry
.type a32_livelog_core1_entry, %function
a32_livelog_core1_entry:
    cpsid   aif, #0x13          @ SVC, IRQ/FIQ/abort masked

    /*
     * Invalidate this core's own L1 data cache (level 1 only: the L2 is
     * shared with core 0 and holds its data). Reset need not have cleared
     * it (an A9's L1 comes out of reset with garbage), and stale valid lines
     * here must never answer a coherency request from core 0.
     */
    mov     r0, #0
    mcr     p15, 2, r0, c0, c0, 0   @ CSSELR: level 1 data
    isb
    mrc     p15, 1, r0, c0, c0, 0   @ CCSIDR
    and     r1, r0, #7
    add     r1, r1, #4              @ log2(line bytes): the set field's shift
    ubfx    r2, r0, #3, #10         @ ways - 1
    ubfx    r3, r0, #13, #15        @ sets - 1
    clz     r4, r2                  @ the way field's shift
.Lset:
    mov     r5, r2
.Lway:
    lsl     r6, r5, r4
    orr     r6, r6, r3, lsl r1
    mcr     p15, 0, r6, c7, c6, 2   @ DCISW
    subs    r5, r5, #1
    bge     .Lway
    subs    r3, r3, #1
    bge     .Lset
    dsb

    mov     r0, #0
    mcr     p15, 0, r0, c7, c5, 0   @ ICIALLU
    mcr     p15, 0, r0, c7, c5, 6   @ BPIALL
    dsb
    isb
    mrc     p15, 0, r0, c1, c0, 0
    bic     r0, r0, #(1 << 0)   @ M off
    bic     r0, r0, #(1 << 1)   @ A off
    bic     r0, r0, #(1 << 2)   @ C off: data accesses go to memory
    bic     r0, r0, #(1 << 13)  @ V off: vectors in the reset page
    orr     r0, r0, #(1 << 11)  @ Z: branch prediction
    orr     r0, r0, #(1 << 12)  @ I: instruction cache
    mcr     p15, 0, r0, c1, c0, 0
    isb
    mov     r0, #0
    mcr     p15, 0, r0, c13, c0, 4  @ TPIDRPRW
    ldr     sp, .L_stack_top
    bl      a32_livelog_core1_main
1:  b       1b

/*
 * Exceptions on core 1: record them in a32_livelog_ctl, then let C report
 * the fault over USB (once) on a stack of its own.
 */
.macro ll_vector name, num
.globl \name
.type \name, %function
\name:
    mov     r1, #\num
    b       ll_fault
.endm

ll_vector a32_livelog_v_undef, 1
ll_vector a32_livelog_v_svc,   2
ll_vector a32_livelog_v_pabt,  3
ll_vector a32_livelog_v_dabt,  4
ll_vector a32_livelog_v_unused, 5
ll_vector a32_livelog_v_irq,   6
ll_vector a32_livelog_v_fiq,   7

ll_fault:
    ldr     r0, .L_ctl
    str     r1, [r0, #(LLC_FAULT_VEC * 4)]
    str     lr, [r0, #(LLC_FAULT_LR * 4)]
    mrs     r2, spsr
    str     r2, [r0, #(LLC_FAULT_PSR * 4)]
    mrc     p15, 0, r2, c5, c0, 0   @ DFSR
    cmp     r1, #3
    mrceq   p15, 0, r2, c5, c0, 1   @ IFSR for a prefetch abort
    str     r2, [r0, #(LLC_FAULT_FSR * 4)]
    mrc     p15, 0, r2, c6, c0, 0   @ DFAR
    cmp     r1, #3
    mrceq   p15, 0, r2, c6, c0, 2   @ IFAR for a prefetch abort
    str     r2, [r0, #(LLC_FAULT_FAR * 4)]
    ldr     r2, [r0, #(LLC_FAULTS * 4)]
    add     r2, r2, #1
    str     r2, [r0, #(LLC_FAULTS * 4)]
    mov     r3, #LL_FAULT
    str     r3, [r0, #(LLC_STATE * 4)]
    dsb
    cmp     r2, #1
    bne     2f                  @ a fault while reporting one: stop here
    ldr     sp, .L_fault_stack_top
    bl      a32_livelog_core1_fault
2:  b       2b

.align 2
.L_stack_top:       .word a32_livelog_stack + A32_LIVELOG_STACK_SIZE
.L_fault_stack_top: .word a32_livelog_fault_stack + 0x1000
.L_ctl:             .word a32_livelog_ctl
