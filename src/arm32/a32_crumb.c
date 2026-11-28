/* SPDX-License-Identifier: MIT */

/*
 * Boot breadcrumbs, see a32_crumb.h. Everything here goes through a fixed
 * physical address and touches no globals, so a32_crumb_entry() can run
 * from a32_start.S before apply_rel(). m1n1 maps DRAM 1:1, so the same
 * address works with the MMU on; each update is cleaned to the point of
 * coherency, because a watchdog reset does not write the caches back.
 */

#include "a32_crumb.h"

#ifdef A32_CRUMB_PHYS

#ifndef A32_CRUMB_BUILD
#define A32_CRUMB_BUILD 0
#endif

#define CRUMB ((volatile u32 *)(A32_CRUMB_PHYS))

static inline u32 crumb_now(void)
{
#ifdef A32_EARLY_WDT_SECS
    return *(volatile u32 *)(A32_WDT_BASE);
#else
    return 0;
#endif
}

static inline void crumb_flush(void)
{
    /* A 32-byte step covers 32- and 64-byte lines; DCCMVAC is harmless with the MMU off */
    for (u32 off = 0; off < CRUMB_WORDS * 4; off += 32)
        __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" ::"r"((u32)(A32_CRUMB_PHYS) + off) : "memory");
    __asm__ volatile("dsb" ::: "memory");
}

static inline int crumb_valid(void)
{
    volatile u32 *c = CRUMB;

    return c[CW_MAGIC] == CRUMB_MAGIC && c[CW_VERSION] == CRUMB_VERSION &&
           c[CW_ATTEMPT_INV] == ~c[CW_ATTEMPT];
}

static inline void crumb_mark(u32 stage)
{
    volatile u32 *c = CRUMB;
    u32 bit = 1u << (stage & 31);

    if (!(c[CW_MASK] & bit)) {
        c[CW_MASK] |= bit;
        c[CW_TICKS + (stage & 31)] = crumb_now();
    }
    c[CW_STAGE] = stage;
}

void a32_crumb_entry(u32 boot_args)
{
    volatile u32 *c = CRUMB;
    u32 attempt = 1;

    if (crumb_valid())
        attempt = c[CW_ATTEMPT] + 1;

    for (u32 i = 0; i < CRUMB_WORDS; i++)
        c[i] = 0;

    c[CW_VERSION] = CRUMB_VERSION;
    c[CW_ATTEMPT] = attempt;
    c[CW_ATTEMPT_INV] = ~attempt;
    c[CW_BOOT_ARGS] = boot_args;
#ifdef A32_EARLY_WDT_SECS
    c[CW_WDT_TICKS] = (u32)(A32_EARLY_WDT_SECS) * 24000000u;
#endif
    c[CW_BUILD] = A32_CRUMB_BUILD;
    c[CW_STAGE] = CRUMB_ENTRY;
    c[CW_MASK] = 1u << CRUMB_ENTRY;
    c[CW_MAGIC] = CRUMB_MAGIC;
    crumb_flush();
    /* Only now read the watchdog counter: a stall here still leaves a record */
    c[CW_TICKS + CRUMB_ENTRY] = crumb_now();
    crumb_flush();
}

void a32_crumb_stage(u32 stage)
{
    if (!crumb_valid())
        return;
    crumb_mark(stage);
    crumb_flush();
}

void a32_crumb_fault(u32 type, u32 pc, u32 lr, u32 far, u32 fsr, u32 spsr)
{
    volatile u32 *c = CRUMB;

    if (!crumb_valid() || c[CW_FAULT_TYPE])
        return; /* keep the first fault */
    c[CW_FAULT_TYPE] = type + 1;
    c[CW_FAULT_PC] = pc;
    c[CW_FAULT_LR] = lr;
    c[CW_FAULT_FAR] = far;
    c[CW_FAULT_FSR] = fsr;
    c[CW_FAULT_SPSR] = spsr;
    c[CW_FAULT_STAGE] = c[CW_STAGE];
    crumb_mark(CRUMB_FAULT);
    crumb_flush();
}

#endif /* A32_CRUMB_PHYS */
