/* SPDX-License-Identifier: MIT */

/*
 * The watchdog of the 32-bit chips (wdt-version 1): the whole device is
 * four registers, a 24 MHz counter, two compare values and a control word.
 *
 * With A32_EARLY_WDT_SECS, a32_start.S arms it before any C code runs, the
 * way iBoot's wdt_enable() does (iBEC n42 12H321 @ 0xbff01bb4: CTRL = 0,
 * BITE = timeout, CUR = 0x80000000, CTRL = 0xc, CUR = 0; iBoot uses 120 s).
 * A hang anywhere before the host talks to the proxy then resets the SoC,
 * and with auto-boot=true the phone comes back up in iOS on its own.
 */

#include "../wdt.h"
#include "../adt.h"
#include "../utils.h"
#include "a32_crumb.h"

#define WDT_CUR_TIME  0x0
#define WDT_BITE_TIME 0x4
#define WDT_BARK_TIME 0x8
#define WDT_CTRL      0xc

#define WDT_CTRL_RESET_EN BIT(2)
#define WDT_CTRL_ENABLE   BIT(3)

#define WDT_TICKS_PER_SEC 24000000u

static u64 wdt_base = 0;

#ifdef A32_EARLY_WDT_SECS
static bool wdt_early_armed = true;
#endif

static u64 wdt_regs(void)
{
#ifdef A32_WDT_BASE
    if (!wdt_base)
        return A32_WDT_BASE;
#endif
    return wdt_base;
}

#if defined(A32_EARLY_WDT_SECS) || (defined(A32_WDT_LINUX_SECS) && A32_WDT_LINUX_SECS > 0)
/* iBoot's wdt_enable() sequence */
static void wdt_arm(u64 base, u32 ticks)
{
    write32(base + WDT_CTRL, 0);
    write32(base + WDT_BITE_TIME, ticks);
    write32(base + WDT_CUR_TIME, 0x80000000);
    write32(base + WDT_CTRL, WDT_CTRL_ENABLE | WDT_CTRL_RESET_EN);
    write32(base + WDT_CUR_TIME, 0);
}
#endif

void wdt_disable(void)
{
    int path[8];
    int node = adt_path_offset_trace(adt, "/arm-io/wdt", path);

    if (node < 0) {
        printf("WDT node not found!\n");
        return;
    }

    if (adt_get_reg(adt, path, "reg", 0, &wdt_base, NULL)) {
        printf("Failed to get WDT reg property!\n");
        wdt_base = 0;
        return;
    }

    printf("WDT registers @ 0x%lx\n", wdt_base);
#ifdef A32_EARLY_WDT_SECS
    if (wdt_early_armed) {
        /* Ours, armed at entry: it stays on until the host talks to the proxy */
        printf("WDT left armed (%d s from entry, now 0x%x ticks)\n", A32_EARLY_WDT_SECS,
               read32(wdt_base + WDT_CUR_TIME));
        return;
    }
#endif
    write32(wdt_base + WDT_CTRL, 0);
    printf("WDT disabled\n");
}

void wdt_proxy_waiting(void)
{
    a32_crumb_stage(CRUMB_PROXY_WAIT);
}

#define WDT_USB_DEBUG_SECS 120u

static void wdt_usb_extend(void)
{
#ifdef A32_EARLY_WDT_SECS
    u64 base = wdt_regs();

    /* No printf here: runs from USB EP0 callbacks where fbcon output breaks timing */
    if (wdt_early_armed && base)
        wdt_arm(base, WDT_USB_DEBUG_SECS * WDT_TICKS_PER_SEC);
#endif
}

void wdt_usb_enumerated(void)
{
    a32_crumb_stage(CRUMB_USB_ENUM);
    wdt_usb_extend();
}

void wdt_usb_configured(void)
{
    a32_crumb_stage(CRUMB_USB_CONFIG);
    wdt_usb_extend();
}

void wdt_usb_opened(void)
{
    a32_crumb_stage(CRUMB_USB_OPEN);
    wdt_usb_extend();
}

void wdt_proxy_connected(void)
{
    static bool seen = false;

    if (seen)
        return;
    seen = true;
    a32_crumb_stage(CRUMB_PROXY_HOST);
#ifdef A32_EARLY_WDT_SECS
    if (wdt_early_armed) {
        write32(wdt_regs() + WDT_CTRL, 0);
        wdt_early_armed = false;
        printf("WDT disarmed: proxy host connected\n");
    }
#endif
}

/* Called by next_stage_enter with the MMU off, right before the jump */
void wdt_handover(void)
{
    u64 base = wdt_regs();

    a32_crumb_stage(CRUMB_HANDOVER);
    if (!base)
        return;
#if defined(A32_WDT_LINUX_SECS) && A32_WDT_LINUX_SECS > 0
    /* The next stage gets a fresh window; it must disarm (CTRL = 0) or be reset */
    wdt_arm(base, (u32)A32_WDT_LINUX_SECS * WDT_TICKS_PER_SEC);
#else
    write32(base + WDT_CTRL, 0);
#endif
#ifdef A32_EARLY_WDT_SECS
    wdt_early_armed = false;
#endif
}

void wdt_reboot(void)
{
    u64 base = wdt_regs();

    if (!base)
        return;

    a32_crumb_stage(CRUMB_REBOOT);
    /* iBoot's wdt_system_reset() (iBEC n42 12H321 @ 0xbff01b84) */
    write32(base + WDT_CTRL, 0);
    write32(base + WDT_BITE_TIME, 1);
    write32(base + WDT_CUR_TIME, 0x80000000);
    write32(base + WDT_CTRL, WDT_CTRL_RESET_EN);
    write32(base + WDT_CUR_TIME, 0);
}

