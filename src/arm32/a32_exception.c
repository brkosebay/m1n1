/* SPDX-License-Identifier: MIT */

#include "../exception.h"
#include "../iodev.h"
#include "../uart.h"
#include "../utils.h"
#include "a32_crumb.h"

extern char _vectors_start[0];
extern char _exc_stack_bot[0];

extern void v_reset(void);
extern void v_undef(void);
extern void v_svc(void);
extern void v_pabt(void);
extern void v_dabt(void);
extern void v_irq(void);
extern void v_fiq(void);

void exc_set_stacks(void *stack_bottom);
void exc_handler(u32 type, struct exc_info *ctx);
void exception_fill_vector_page(u32 *page);
#ifdef M1N1_DIAG_FB
void a32_diag_stripe(u32 idx, u32 rgb, const char *label);
void a32_diag_exc(u32 type, u32 pc, u32 rel, u32 lr, u32 fsr, u32 far);
#endif

volatile enum exc_guard_t exc_guard = GUARD_OFF;
volatile int exc_count = 0;

enum {
    EXC_RESET = 0,
    EXC_UNDEF = 1,
    EXC_SVC = 2,
    EXC_PABT = 3,
    EXC_DABT = 4,
    EXC_IRQ = 6,
    EXC_FIQ = 7,
};

static const char *const exc_names[8] = {
    "reset",          "undefined instruction", "supervisor call", "prefetch abort",
    "data abort",     "?",                     "IRQ",             "FIQ",
};

static const char *const mode_names[32] = {
    [0x10] = "user", [0x11] = "FIQ",        [0x12] = "IRQ",    [0x13] = "supervisor",
    [0x17] = "abort", [0x1b] = "undefined", [0x1f] = "system",
};

void exception_fill_vector_page(u32 *page)
{
    /*
     * 64-byte high-vector trampoline page (mapped at 0xffff0000 with SCTLR.V=1
     * on CPUs without VBAR/Security Extensions, such as Apple A6 Swift).
     */
    for (int i = 0; i < 8; i++)
        page[i] = 0xe59ff018; /* ldr pc, [pc, #0x18] */
    page[8] = (u32)v_reset;
    page[9] = (u32)v_undef;
    page[10] = (u32)v_svc;
    page[11] = (u32)v_pabt;
    page[12] = (u32)v_dabt;
    page[13] = (u32)v_reset;
    page[14] = (u32)v_irq;
    page[15] = (u32)v_fiq;
}

void exception_initialize(void)
{
    /* Keep async aborts, IRQ, and FIQ masked across vector setup */
    __asm__ volatile("cpsid aif" ::: "memory");
    sysop("dsb");
    sysop("isb");

    exc_set_stacks(_exc_stack_bot);
    a32_crumb_stage(CRUMB_EXC_STACKS);
#ifdef M1N1_DIAG_FB
    a32_diag_stripe(2, 0x00ffc000, "2:EXC_SET_STACKS OK"); /* 2: GOLD */
#endif

    /* Clear SCTLR.V first; vectors live at VBAR (if implemented) or 0xffff0000 post-MMU */
    cp15_write(CP15_SCTLR, cp15_read(CP15_SCTLR) & ~SCTLR_V);
    sysop("dsb");
    sysop("isb");

    /* Verify relocated vector table is readable and holds ARM branch instructions */
    u32 v0 = read32((u32)_vectors_start);
    u32 v4 = read32((u32)_vectors_start + 0x10);
    if ((v0 & 0xff000000) != 0xea000000 || (v4 & 0xff000000) != 0xea000000)
        a32_crumb_fault(0, (u32)_vectors_start, v0, v4, cp15_read(CP15_ID_PFR1),
                        cp15_read(CP15_SCTLR));
    a32_crumb_stage(CRUMB_EXC_PRE_VBAR);

    if (cpu_has_vbar()) {
        cp15_write(CP15_VBAR, (u32)_vectors_start);
        sysop("isb");
    }
    a32_crumb_stage(CRUMB_EXC_POST_VBAR);
}

void exception_shutdown(void)
{
}

static void print_exception(u32 type, struct exc_info *ctx, u32 fsr, u32 far)
{
    const char *mode = mode_names[ctx->spsr & 0x1f];
    u32 *r = ctx->regs;

    printf("Exception: %s\n", exc_names[type & 7]);
    printf("Exception taken from %s mode\n", mode ? mode : "?");
    printf("MPIDR: 0x%x\n", cp15_read(CP15_MPIDR));
    printf("Registers: (@%p)\n", ctx);
    printf("  r0-r3: %08x %08x %08x %08x\n", r[0], r[1], r[2], r[3]);
    printf("  r4-r7: %08x %08x %08x %08x\n", r[4], r[5], r[6], r[7]);
    printf(" r8-r11: %08x %08x %08x %08x\n", r[8], r[9], r[10], r[11]);
    printf("    r12: %08x\n", r[12]);
    printf("PC:       0x%x (rel: 0x%x)\n", ctx->pc, ctx->pc - (u32)_base);
    printf("LR:       0x%x (rel: 0x%x)\n", ctx->lr, ctx->lr - (u32)_base);
    printf("SP:       0x%x\n", ctx->sp);
    printf("SPSR:     0x%x\n", ctx->spsr);
    if (type == EXC_DABT || type == EXC_PABT) {
        printf("FAR:      0x%x\n", far);
        printf("FSR:      0x%x\n", fsr);
    }
}

void exc_handler(u32 type, struct exc_info *ctx)
{
    u32 fsr = 0, far = 0;

    if (type == EXC_DABT) {
        fsr = cp15_read(CP15_DFSR);
        far = cp15_read(CP15_DFAR);
    } else if (type == EXC_PABT) {
        fsr = cp15_read(CP15_IFSR);
        far = cp15_read(CP15_IFAR);
    }

    if (!(exc_guard & GUARD_SILENT))
        print_exception(type, ctx, fsr, far);

    switch (exc_guard & GUARD_TYPE_MASK) {
        case GUARD_SKIP:
            ctx->pc += 4;
            break;
        case GUARD_MARK: {
            /* A load that faulted returns a recognisable value in its Rt */
            u32 insn = type == EXC_DABT ? read32(ctx->pc) : 0;
            u32 rt = (insn >> 12) & 0xf;

            if (type == EXC_DABT && rt < 13)
                ctx->regs[rt] = 0xabad1dea;
            ctx->pc += 4;
            break;
        }
        case GUARD_RETURN:
            /* Leave the function that faulted: a 64-bit result is r1:r0 */
            ctx->regs[0] = 0xabad1dea;
            ctx->regs[1] = 0xacce5515;
            ctx->pc = ctx->lr;
            exc_guard = GUARD_OFF;
            break;
        case GUARD_OFF:
        default:
            a32_crumb_fault(type, ctx->pc, ctx->lr, far, fsr, ctx->spsr);
#ifdef M1N1_DIAG_FB
            a32_diag_exc(type, ctx->pc, ctx->pc - (u32)_base, ctx->lr, fsr, far);
#endif
            printf("Unhandled exception, rebooting...\n");
            flush_and_reboot();
    }

    exc_count++;

    if (!(exc_guard & GUARD_SILENT))
        printf("Recovering from exception (PC=0x%x)\n", ctx->pc);
}
