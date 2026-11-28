/* SPDX-License-Identifier: MIT */

/*
 * Live boot log for the 32-bit chips (A32_LIVELOG; linux-a9
 * docs/a6/n42-livelog.md).
 *
 * A board that gives no serial port and keeps nothing in RAM across a
 * reset (N42: iBoot wipes DRAM and PRAM on the way back to iOS) can still
 * show its boot log live: the second core never goes to Linux. It stays in
 * m1n1 and copies Linux's log ring (earlycon=pram, pointed at DRAM) to the
 * host over m1n1's own USB serial, which only it touches.
 *
 * Core 0, before the payload: brings USB up with the pull-up off, takes it
 * away from the console and the proxy, and moves the heap into what will be
 * Linux's RAM, so the kernel, its tree and the initrd land there while m1n1,
 * its USB state and the ring stay below A32_LIVELOG_LINUX_BASE.
 * Core 0, MMU off, right before the jump: starts core 1 through the PMGR,
 * waits for it, hands the watchdog over and lets core 1 go.
 * Core 1: MMU and data cache off, interrupts masked, no WFI. Pull-up on,
 * then forever: USB events, and whatever is new in the ring goes out on the
 * first serial port. It never touches the watchdog.
 *
 * Linux gets a tree where its RAM starts at A32_LIVELOG_LINUX_BASE, the
 * ring is reserved, the USB controller and PHY are disabled, only the boot
 * CPU exists, and the command line says earlycon=pram,<ring>,<size>
 * maxcpus=1 clk_ignore_unused.
 */

#include "a32_livelog.h"
#include "../adt.h"
#include "../heapblock.h"
#include "../iodev.h"
#include "../memory.h"
#include "../usb.h"
#include "../usb_dwc2.h"
#include "../utils.h"
#include "../vsprintf.h"
#include "../wdt.h"
#include "../xnuboot.h"
#include "string.h"

#include "../libfdt/libfdt.h"

/* Linux's ring header (apple_pram_klog.c), little-endian words */
#define KLOG_MAGIC     0x676f6c6b /* 'klog' */
#define KLOG_HDR_SIZE  32
#define KLOG_W_MAGIC   0
#define KLOG_W_BUFSIZE 2
#define KLOG_W_WPOS    3
#define KLOG_W_SEQ     4

/* PMGR core control (S5L8940X/S5L8950X; linux-a9 platsmp.c) */
#define PMGR_CORE_START 0x1214
#define PMGR_CORE_RUN   0x1220
#define CORE1_MASK      BIT(1) /* MPIDR Aff0 = 1 (ADT /cpus/cpu1 reg = 1) */

/* The zImage goes this far into Linux's RAM; the kernel (~25 MiB + bss) unpacks below it */
#define ZIMAGE_OFFSET (64U << 20)

/* m1n1's console ring (iodev.c) */
#define CONSOLE_BUFFER_SIZE 8192
extern char con_buf[];
extern size_t con_wp;
extern struct iodev iodev_usb_vuart;
extern const char *const m1n1_version;

volatile u32 a32_livelog_ctl[LLC_WORDS];
u8 a32_livelog_stack[A32_LIVELOG_STACK_SIZE] ALIGNED(64);
u8 a32_livelog_fault_stack[0x1000] ALIGNED(64);

void a32_livelog_core1_entry(void);
void a32_livelog_v_undef(void);
void a32_livelog_v_svc(void);
void a32_livelog_v_pabt(void);
void a32_livelog_v_dabt(void);
void a32_livelog_v_unused(void);
void a32_livelog_v_irq(void);
void a32_livelog_v_fiq(void);
void a32_livelog_core1_main(void);
void a32_livelog_core1_fault(void);

static bool ll_active;
static dwc2_dev_t *ll_usb;
static u64 ll_pmgr;

_Static_assert((A32_LIVELOG_RING & 0xfffff) == 0, "the ring must start a 1 MiB section");
_Static_assert(A32_LIVELOG_SIZE <= 0x100000, "Linux maps the ring as one 1 MiB section");
_Static_assert(A32_LIVELOG_RING + A32_LIVELOG_SIZE <= A32_LIVELOG_LINUX_BASE,
               "the ring must sit below Linux's RAM");
_Static_assert((A32_LIVELOG_LINUX_BASE & ((128U << 20) - 1)) == 0,
               "the zImage decompressor rounds to 128 MiB");

bool a32_livelog_active(void)
{
    return ll_active;
}

u32 a32_livelog_linux_base(void)
{
    return A32_LIVELOG_LINUX_BASE;
}

/* ---- USB output (either core, MMU off) ---- */

/* Nothing to do: a few microseconds off the bus (no WFI, no memory traffic) */
static void ll_pause(void)
{
    for (int i = 0; i < 2000; i++)
        __asm__ volatile("nop");
}

static void ll_write(const void *buf, size_t len)
{
    if (len)
        usb_dwc2_write(ll_usb, CDC_ACM_PIPE_0, buf, len);
}

static void ll_puts(const char *s)
{
    ll_write(s, strlen(s));
}

static void ll_printf(const char *fmt, ...)
{
    char buf[256];
    va_list args;

    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n > (int)sizeof(buf) - 1)
        n = sizeof(buf) - 1;
    if (n > 0)
        ll_write(buf, n);
}

/* What m1n1 printed before the jump, from its console ring */
static void ll_send_m1n1_log(void)
{
    size_t wp = con_wp;
    size_t n = wp < CONSOLE_BUFFER_SIZE ? wp : CONSOLE_BUFFER_SIZE;
    size_t pos = wp - n;

    ll_puts("### livelog: m1n1 log (tail) ---\r\n");
    while (n) {
        size_t idx = pos % CONSOLE_BUFFER_SIZE;
        size_t chunk = min(n, (size_t)CONSOLE_BUFFER_SIZE - idx);

        ll_write(&con_buf[idx], chunk);
        pos += chunk;
        n -= chunk;
    }
    ll_puts("\r\n### livelog: end of m1n1 log ---\r\n");
}

static void ll_banner(bool linux_running)
{
    ll_printf("\r\n### livelog: m1n1 %s; Linux klog ring at 0x%x (0x%x bytes); "
              "forwarded %u, lost %u\r\n",
              m1n1_version, A32_LIVELOG_RING, A32_LIVELOG_SIZE, a32_livelog_ctl[LLC_RD],
              a32_livelog_ctl[LLC_LOST]);
    if (!linux_running)
        ll_printf("### livelog: core 1 did not start (state %u); Linux was NOT started; "
                  "the watchdog will reset the phone\r\n",
                  a32_livelog_ctl[LLC_STATE]);
}

/*
 * The forwarding loop. With linux_running false (core 1 never came up) it
 * only tells the host so, from core 0, until the watchdog resets the SoC.
 */
static void __attribute__((noreturn)) ll_forward(bool linux_running)
{
    volatile u32 *hdr = (volatile u32 *)A32_LIVELOG_RING;
    const volatile u8 *text = (const volatile u8 *)(A32_LIVELOG_RING + KLOG_HDR_SIZE);
    bool open = false, tail_sent = false, ring_seen = false;
    u32 rd = 0, seq = 0, bsz = 0;
    u8 buf[512];

    usb_dwc2_set_pullup(ll_usb, true);
    a32_livelog_ctl[LLC_STATE] = LL_CONNECTED;

    for (;;) {
        a32_livelog_ctl[LLC_HEARTBEAT]++;
        usb_dwc2_handle_events(ll_usb);

        if (!usb_dwc2_can_write(ll_usb, CDC_ACM_PIPE_0)) {
            open = false;
            ll_pause();
            continue;
        }
        if (!open) {
            open = true;
            a32_livelog_ctl[LLC_STATE] = LL_OPEN;
            ll_banner(linux_running);
            if (!tail_sent) {
                ll_send_m1n1_log();
                tail_sent = true;
            }
        }
        if (!linux_running) {
            ll_pause();
            continue;
        }

        if (hdr[KLOG_W_MAGIC] != KLOG_MAGIC) {
            ring_seen = false;
            ll_pause();
            continue;
        }
        if (!ring_seen || hdr[KLOG_W_SEQ] != seq) {
            u32 size = hdr[KLOG_W_BUFSIZE];

            if (!size || size > A32_LIVELOG_SIZE - KLOG_HDR_SIZE)
                continue;
            ring_seen = true;
            seq = hdr[KLOG_W_SEQ];
            bsz = size;
            rd = 0;
            ll_printf("\r\n### livelog: Linux ring up (seq %u, %u bytes)\r\n", seq, bsz);
        }

        u32 wp = hdr[KLOG_W_WPOS];
        if (wp == rd) {
            ll_pause();
            continue;
        }
        if (wp - rd > bsz) {
            u32 lost = wp - rd - bsz;

            a32_livelog_ctl[LLC_LOST] += lost;
            rd = wp - bsz;
            ll_printf("\r\n### livelog: lost %u bytes (ring overrun)\r\n", lost);
        }

        while (rd != wp) {
            u32 idx = rd % bsz;
            u32 n = wp - rd;

            if (n > bsz - idx)
                n = bsz - idx;
            if (n > sizeof(buf))
                n = sizeof(buf);
            for (u32 i = 0; i < n; i++)
                buf[i] = text[idx + i];
            /* Overwritten while we copied it: the overrun check above catches up */
            if (hdr[KLOG_W_WPOS] - rd > bsz)
                break;

            size_t sent = usb_dwc2_write(ll_usb, CDC_ACM_PIPE_0, buf, n);
            rd += n;
            a32_livelog_ctl[LLC_RD] = rd;
            if (sent < n)
                break; /* the host closed the port */
        }
    }
}

/* ---- core 1 ---- */

void a32_livelog_core1_main(void)
{
    a32_livelog_ctl[LLC_STATE] = LL_ALIVE;
    sysop("dsb");

    /* Core 0 hands the watchdog over first, then lets go */
    while (!a32_livelog_ctl[LLC_GO])
        ;
    ll_forward(true);
}

/* From a32_livelog_asm.S, once, on a stack of its own */
void a32_livelog_core1_fault(void)
{
    ll_printf("\r\n### livelog: core 1 exception %u at 0x%x (psr 0x%x fsr 0x%x far 0x%x); "
              "forwarding stopped\r\n",
              a32_livelog_ctl[LLC_FAULT_VEC], a32_livelog_ctl[LLC_FAULT_LR],
              a32_livelog_ctl[LLC_FAULT_PSR], a32_livelog_ctl[LLC_FAULT_FSR],
              a32_livelog_ctl[LLC_FAULT_FAR]);
    /* Keep answering the host so the port stays up and the message gets read */
    for (;;)
        usb_dwc2_handle_events(ll_usb);
}

/* ---- core 0 ---- */

int a32_livelog_prepare(void)
{
    int path[8];
    u32 ram = cur_boot_args.phys_base;
    u32 top = ram + cur_boot_args.mem_size;

    if (A32_LIVELOG_RING <= ram || A32_LIVELOG_LINUX_BASE + (256U << 20) > top) {
        printf("livelog: ring 0x%x / Linux base 0x%x do not fit RAM 0x%x..0x%x\n",
               A32_LIVELOG_RING, A32_LIVELOG_LINUX_BASE, ram, top);
        return -1;
    }

    if (adt_path_offset_trace(adt, "/arm-io/pmgr", path) < 0 ||
        adt_get_reg(adt, path, "reg", 0, &ll_pmgr, NULL)) {
        printf("livelog: no /arm-io/pmgr, cannot start core 1\n");
        return -1;
    }

    usb_init();
    usb_iodev_init();
    ll_usb = iodev_get_opaque(IODEV_USB0);
    if (!ll_usb) {
        printf("livelog: USB did not come up\n");
        return -1;
    }
    /* Only core 1 uses the port, and the host sees it once core 1 runs */
    usb_dwc2_set_pullup(ll_usb, false);
    iodev_set_usage(IODEV_USB0, 0);
    iodev_usb_vuart.usage = 0;

    u32 heap = (u32)heapblock_alloc_aligned(0, 1);
    if (heap >= A32_LIVELOG_RING) {
        printf("livelog: the heap (0x%x) already reaches the ring\n", heap);
        a32_livelog_abort();
        return -1;
    }

    /* No magic until Linux writes its header */
    memset((void *)A32_LIVELOG_RING, 0, KLOG_HDR_SIZE);
    dc_civac_range((void *)A32_LIVELOG_RING, KLOG_HDR_SIZE);

    /* From here on the heap (kernel, tree, initrd) is Linux's RAM */
    heapblock_alloc_aligned(A32_LIVELOG_LINUX_BASE + ZIMAGE_OFFSET - heap, 1);

    for (int i = 0; i < LLC_WORDS; i++)
        a32_livelog_ctl[i] = 0;
    ll_active = true;
    printf("livelog: ring 0x%x+0x%x, Linux RAM from 0x%x, PMGR 0x%lx; core 1 will stream it\n",
           A32_LIVELOG_RING, A32_LIVELOG_SIZE, A32_LIVELOG_LINUX_BASE, ll_pmgr);
    return 0;
}

/* No payload after all: the port goes back to the proxy */
void a32_livelog_abort(void)
{
    ll_active = false;
    if (!ll_usb)
        return;
    iodev_set_usage(IODEV_USB0, USAGE_CONSOLE | USAGE_UARTPROXY);
    iodev_usb_vuart.usage = USAGE_UARTPROXY;
    usb_dwc2_set_pullup(ll_usb, true);
}

/* MMU and caches off (mmu_shutdown has written everything back), right before the jump */
void a32_livelog_launch(void)
{
    if (!ll_active)
        return;

    /* Reset and exception vectors for core 1 in the page physical 0 aliases */
    volatile u32 *page = (volatile u32 *)(u32)cur_boot_args.phys_base;
    for (int i = 0; i < 8; i++)
        page[i] = 0xe59ff018; /* ldr pc, [pc, #0x18] */
    page[8] = (u32)a32_livelog_core1_entry;
    page[9] = (u32)a32_livelog_v_undef;
    page[10] = (u32)a32_livelog_v_svc;
    page[11] = (u32)a32_livelog_v_pabt;
    page[12] = (u32)a32_livelog_v_dabt;
    page[13] = (u32)a32_livelog_v_unused;
    page[14] = (u32)a32_livelog_v_irq;
    page[15] = (u32)a32_livelog_v_fiq;

    a32_livelog_ctl[LLC_GO] = 0;
    a32_livelog_ctl[LLC_STATE] = LL_KICKED;
    sysop("dsb");

    write32(ll_pmgr + PMGR_CORE_START, CORE1_MASK);
    write32(ll_pmgr + PMGR_CORE_RUN, CORE1_MASK);
    sysop("dsb");

    u64 deadline = timeout_calculate(1000000);
    while (a32_livelog_ctl[LLC_STATE] < LL_ALIVE && !timeout_expired(deadline))
        ;

    if (a32_livelog_ctl[LLC_STATE] < LL_ALIVE) {
        /* No second core: say so over USB instead of booting Linux blind */
        ll_forward(false);
    }

    /* Before core 1 can see the host: the watchdog belongs to Linux now */
    wdt_handover();
    a32_livelog_ctl[LLC_GO] = 1;
    sysop("dsb");
}

/* ---- the tree Linux gets ---- */

static int ll_fdt_disable_usb(void *dt)
{
    for (;;) {
        int node = -1, hit = -1, len;

        while ((node = fdt_node_offset_by_compatible(dt, node, "snps,dwc2")) >= 0) {
            const char *st = fdt_getprop(dt, node, "status", NULL);
            if (!st || strcmp(st, "disabled")) {
                hit = node;
                break;
            }
        }
        if (hit < 0)
            return 0;

        const fdt32_t *phys = fdt_getprop(dt, hit, "phys", &len);
        u32 phy = (phys && len >= 4) ? fdt32_to_cpu(phys[0]) : 0;

        if (fdt_setprop_string(dt, hit, "status", "disabled"))
            return -1;
        if (phy) {
            int pnode = fdt_node_offset_by_phandle(dt, phy);
            if (pnode >= 0 && fdt_setprop_string(dt, pnode, "status", "disabled"))
                return -1;
        }
        printf("livelog: USB controller%s disabled for Linux\n", phy ? " and PHY" : "");
    }
}

/* Only the boot CPU: core 1 is busy */
static int ll_fdt_cpus(void *dt)
{
    u32 me = cp15_read(CP15_MPIDR) & 0xff;
    int cpus = fdt_path_offset(dt, "/cpus");

    if (cpus < 0)
        return 0;
    fdt_delprop(dt, cpus, "apple,cpu-reset-page");

    for (;;) {
        int node, victim = -1, len;

        cpus = fdt_path_offset(dt, "/cpus");
        fdt_for_each_subnode(node, dt, cpus)
        {
            const char *type = fdt_getprop(dt, node, "device_type", NULL);
            const fdt32_t *reg = fdt_getprop(dt, node, "reg", &len);

            if (!type || strcmp(type, "cpu") || !reg || len < 4)
                continue;
            if ((fdt32_to_cpu(reg[0]) & 0xff) != me) {
                victim = node;
                break;
            }
        }
        if (victim < 0)
            return 0;
        printf("livelog: removing %s from the tree\n", fdt_get_name(dt, victim, NULL));
        if (fdt_del_node(dt, victim))
            return -1;
    }
}

static int ll_fdt_reserve(void *dt)
{
    char name[32];
    fdt32_t cells[4];
    int n = 0;
    int rm = fdt_path_offset(dt, "/reserved-memory");

    if (rm < 0) {
        rm = fdt_add_subnode(dt, 0, "reserved-memory");
        if (rm < 0 ||
            fdt_setprop_u32(dt, rm, "#address-cells", fdt_address_cells(dt, 0)) ||
            fdt_setprop_u32(dt, rm, "#size-cells", fdt_size_cells(dt, 0)) ||
            fdt_setprop(dt, rm, "ranges", NULL, 0))
            return -1;
    }

    snprintf(name, sizeof(name), "livelog@%x", A32_LIVELOG_RING);
    int node = fdt_add_subnode(dt, rm, name);
    if (node < 0)
        return -1;
    rm = fdt_parent_offset(dt, node);

    int ac = fdt_address_cells(dt, rm);
    int sc = fdt_size_cells(dt, rm);
    if (ac < 1 || ac > 2 || sc < 1 || sc > 2)
        return -1;
    if (ac == 2)
        cells[n++] = cpu_to_fdt32(0);
    cells[n++] = cpu_to_fdt32(A32_LIVELOG_RING);
    if (sc == 2)
        cells[n++] = cpu_to_fdt32(0);
    cells[n++] = cpu_to_fdt32(A32_LIVELOG_SIZE);

    if (fdt_setprop(dt, node, "reg", cells, n * sizeof(fdt32_t)) ||
        fdt_setprop(dt, node, "no-map", NULL, 0))
        return -1;
    return 0;
}

static bool ll_drop_arg(const char *tok, size_t len)
{
    static const char *const drop[] = {"earlycon", "maxcpus=", "nosmp", "nr_cpus="};

    for (size_t i = 0; i < ARRAY_SIZE(drop); i++) {
        size_t dl = strlen(drop[i]);
        if (len >= dl && !memcmp(tok, drop[i], dl))
            return true;
    }
    return false;
}

static int ll_fdt_bootargs(void *dt)
{
    static char args[1024];
    char tail[96];
    size_t used = 0;
    int len = 0;
    int chosen = fdt_path_offset(dt, "/chosen");

    if (chosen < 0)
        return -1;

    const char *old = fdt_getprop(dt, chosen, "bootargs", &len);
    for (int i = 0; old && i < len && old[i];) {
        while (i < len && old[i] == ' ')
            i++;
        int start = i;
        while (i < len && old[i] && old[i] != ' ')
            i++;
        size_t tl = i - start;
        if (!tl || ll_drop_arg(&old[start], tl))
            continue;
        if (used + tl + 1 >= sizeof(args) - sizeof(tail))
            break;
        memcpy(&args[used], &old[start], tl);
        used += tl;
        args[used++] = ' ';
    }

    snprintf(tail, sizeof(tail), "earlycon=pram,0x%x,0x%x maxcpus=1 clk_ignore_unused",
             A32_LIVELOG_RING, A32_LIVELOG_SIZE);
    memcpy(&args[used], tail, strlen(tail) + 1);

    if (fdt_setprop_string(dt, chosen, "bootargs", args))
        return -1;
    printf("livelog: bootargs = '%s'\n", args);
    return 0;
}

int a32_livelog_fdt(void *dt)
{
    if (!ll_active)
        return 0;
    if (ll_fdt_disable_usb(dt) || ll_fdt_cpus(dt) || ll_fdt_reserve(dt) || ll_fdt_bootargs(dt)) {
        printf("livelog: FDT edits failed\n");
        return -1;
    }
    return 0;
}
