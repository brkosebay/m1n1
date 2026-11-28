/* SPDX-License-Identifier: MIT */

/*
 * Boot breadcrumbs for unattended bring-up: a 256-byte record in DRAM that
 * survives a watchdog reset, so the next iOS boot can read how far m1n1 got.
 *
 * Built only with A32_CRUMB_PHYS (N42: 0xbfffc400, the tail of the input ring
 * of iBoot's shared-memory console in pram@BFFFC000; iBoot writes only the
 * header, the output ring at +0x500 and the last 16 bytes, and iOS 8 leaves
 * pram alone while it carries the 'SHMC' magic). Without it every call is a
 * no-op.
 *
 * Layout (u32 words, little endian), version 1:
 *   0x00 magic 'm1bc' (0x6362316d)   0x04 version (1)
 *   0x08 attempt                     0x0c ~attempt
 *   0x10 last stage                  0x14 bit mask of stages reached
 *   0x18 boot_args (r0 at entry)     0x1c watchdog timeout, ticks (0 = off)
 *   0x20 fault type + 1 (0 = none)   0x24 fault pc
 *   0x28 fault lr                    0x2c fault far
 *   0x30 fault fsr                   0x34 fault spsr
 *   0x38 stage when it faulted       0x3c build id
 *   0x40 ticks[32]: watchdog counter (24 MHz, from entry) when each stage
 *        was first reached
 * The attempt number goes up by one at every entry, so a reader compares it
 * with the value it saw before the flight instead of clearing the record.
 */

#ifndef __A32_CRUMB_H__
#define __A32_CRUMB_H__

#include "../types.h"

#define CRUMB_MAGIC   0x6362316d
#define CRUMB_VERSION 1
#define CRUMB_WORDS   64

enum crumb_word {
    CW_MAGIC = 0,
    CW_VERSION,
    CW_ATTEMPT,
    CW_ATTEMPT_INV,
    CW_STAGE,
    CW_MASK,
    CW_BOOT_ARGS,
    CW_WDT_TICKS,
    CW_FAULT_TYPE,
    CW_FAULT_PC,
    CW_FAULT_LR,
    CW_FAULT_FAR,
    CW_FAULT_FSR,
    CW_FAULT_SPSR,
    CW_FAULT_STAGE,
    CW_BUILD,
    CW_TICKS,
};

/* Stage codes; keep in sync with scripts/a6/n42tool (linux-a9) */
enum crumb_stage {
    CRUMB_ENTRY = 1,    /* a32_start.S, before relocation */
    CRUMB_START_C,      /* _start_c, boot_args copied */
    CRUMB_EXC_INIT,     /* exception_initialize() returned */
    CRUMB_UART_INIT,    /* uart_init() returned */
    CRUMB_DEVINFO,      /* get_device_info() returned */
    CRUMB_TIME_INIT,    /* time_init() returned */
    CRUMB_MAIN,         /* m1n1_main() entered */
    CRUMB_HEAP,         /* firmware_init() + heapblock_init() returned */
    CRUMB_MMU,          /* mmu_init() returned */
    CRUMB_WDT,          /* wdt_disable() returned */
    CRUMB_FB,           /* fb_init() + logo done */
    CRUMB_PAYLOAD,      /* checking for payloads */
    CRUMB_USB_INIT,     /* entering usb_init() */
    CRUMB_USB_DONE,     /* usb_init() + usb_iodev_init() returned */
    CRUMB_PROXY_WAIT,   /* uartproxy_run() waiting for the host */
    CRUMB_PROXY_HOST,   /* first valid proxy request from the host */
    CRUMB_NEXT_STAGE,   /* payload found, shutting down for the next stage */
    CRUMB_HANDOVER,     /* next_stage_enter, MMU off, jumping */
    CRUMB_REBOOT,       /* wdt_reboot() */
    CRUMB_DIAG_FB0,     /* stripe 0: initial FB draw done */
    CRUMB_TPIDR,        /* stripe 1: SCTLR.A cleared + TPIDRPRW zeroed */
    CRUMB_EXC_STACKS,   /* stripe 2: exc_set_stacks() done, pre-VBAR */
    CRUMB_EXC_PRE_VBAR, /* SCTLR.V=0 + vector readback verified, pre-VBAR write */
    CRUMB_EXC_POST_VBAR,/* VBAR written (or skipped on !SecurityExt) + ISB */
    CRUMB_USB_ENUM,     /* DWC2 ENUMDone / SET_ADDRESS (enumerated by host) */
    CRUMB_USB_CONFIG,   /* host sent SET_CONFIGURATION(1) (USB configured) */
    CRUMB_USB_OPEN,     /* host sent SET_CTRL_LINE_STATE DTR=1 */
    CRUMB_FAULT = 31,   /* unhandled exception (see the fault words) */
};

#ifdef A32_CRUMB_PHYS
/* Safe before relocation: touches no globals */
void a32_crumb_entry(u32 boot_args);
void a32_crumb_stage(u32 stage);
void a32_crumb_fault(u32 type, u32 pc, u32 lr, u32 far, u32 fsr, u32 spsr);
#else
static inline void a32_crumb_entry(u32 boot_args)
{
    (void)boot_args;
}
static inline void a32_crumb_stage(u32 stage)
{
    (void)stage;
}
static inline void a32_crumb_fault(u32 type, u32 pc, u32 lr, u32 far, u32 fsr, u32 spsr)
{
    (void)type;
    (void)pc;
    (void)lr;
    (void)far;
    (void)fsr;
    (void)spsr;
}
#endif

#endif
