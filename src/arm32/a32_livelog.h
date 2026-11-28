/* SPDX-License-Identifier: MIT */

/*
 * Live boot log (A32_LIVELOG): the second core stays in m1n1 and streams the
 * kernel's log ring over m1n1's USB serial while the first core runs Linux.
 * See linux-a9 docs/a6/n42-livelog.md.
 */

#ifndef A32_LIVELOG_H
#define A32_LIVELOG_H

#ifndef __ASSEMBLER__
#include "../types.h"
#endif

/*
 * The ring: Linux's earlycon=pram format (arch/arm/mach-apple/apple_pram_klog.c),
 * a 32-byte header and the text behind it, in the last MiB below Linux's RAM.
 */
#ifndef A32_LIVELOG_RING
#define A32_LIVELOG_RING 0x87f00000
#endif
#ifndef A32_LIVELOG_SIZE
#define A32_LIVELOG_SIZE 0x100000
#endif
/* Linux gets RAM from here up; m1n1, its heap and the ring stay below */
#ifndef A32_LIVELOG_LINUX_BASE
#define A32_LIVELOG_LINUX_BASE 0x88000000
#endif

/* Words of a32_livelog_ctl, shared with a32_livelog_asm.S */
#define LLC_STATE     0
#define LLC_GO        1
#define LLC_HEARTBEAT 2
#define LLC_FAULTS    3
#define LLC_FAULT_VEC 4
#define LLC_FAULT_LR  5
#define LLC_FAULT_PSR 6
#define LLC_FAULT_FSR 7
#define LLC_FAULT_FAR 8
#define LLC_RD        9
#define LLC_LOST      10
#define LLC_WORDS     16

/* LLC_STATE */
#define LL_OFF       0
#define LL_KICKED    1 /* core 0 wrote the reset page and started core 1 */
#define LL_ALIVE     2 /* core 1 runs m1n1 code */
#define LL_CONNECTED 3 /* core 1 turned the USB pull-up on */
#define LL_OPEN      4 /* the host opened the serial port */
#define LL_FAULT     5 /* core 1 took an exception */

#define A32_LIVELOG_STACK_SIZE 0x4000

#ifndef __ASSEMBLER__
#ifdef A32_LIVELOG
int a32_livelog_prepare(void);
void a32_livelog_abort(void);
bool a32_livelog_active(void);
u32 a32_livelog_linux_base(void);
int a32_livelog_fdt(void *dt);
void a32_livelog_launch(void);
#else
static inline int a32_livelog_prepare(void)
{
    return -1;
}
static inline void a32_livelog_abort(void)
{
}
static inline bool a32_livelog_active(void)
{
    return false;
}
static inline u32 a32_livelog_linux_base(void)
{
    return 0;
}
static inline int a32_livelog_fdt(void *dt)
{
    (void)dt;
    return 0;
}
static inline void a32_livelog_launch(void)
{
}
#endif
#endif

#endif
