/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * BALDUR (TB323FU / SM8850P) Userspace Control & Telemetry sysctl bridge.
 *
 * Compiled as pure BSD C (bsd/DEVELOPMENT/kern_exec.o.json) so SYSCTL_DECL(_machdep)
 * and sysctl_register_oid() bind directly to XNU's C sysctl__machdep_children.
 * CTLFLAG_ANYBODY allows non-root Y700Control.app to control brightness, 4-way
 * rotation, soft-blank, hardware HID keystrokes, and 1-click OS switching.
 */

#include <libkern/libkern.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

extern void baldur_cpu_temps(int32_t *out_e, int32_t *out_p, int32_t *out_g, uint32_t *out_therm)
    __attribute__((weak_import));
extern void baldur_cpu_diag(uint32_t *out_mode, uint32_t *out_ready,
                            int32_t *out_m0, int32_t *out_m1,
                            uint32_t *out_mhz0, uint32_t *out_mhz1,
                            uint32_t *out_therm, uint64_t *out_boosts,
                            uint32_t *out_changes) __attribute__((weak_import));
extern int baldur_backlight_get_pct(void) __attribute__((weak_import));
extern int baldur_backlight_set_pct(int pct) __attribute__((weak_import));
extern unsigned baldur_gop_get_rotate(void) __attribute__((weak_import));
extern void baldur_gop_set_rotate(unsigned rot) __attribute__((weak_import));
extern void baldur_touch_set_rotate(uint32_t deg) __attribute__((weak_import));
extern int baldur_gop_is_soft_blank(void) __attribute__((weak_import));
extern void baldur_gop_set_soft_blank(int blank) __attribute__((weak_import));
extern int baldur_power_action(int action) __attribute__((weak_import));
extern int baldur_kbd_key(uint8_t usage, uint8_t mods) __attribute__((weak_import));
extern int baldur_kbd_consumer(uint8_t bit) __attribute__((weak_import));

static int
baldur_sysctl_temp SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int32_t te = -9999, tp = -9999, tg = -9999;
    uint32_t tl = 0u;
    if (baldur_cpu_temps != NULL) {
        baldur_cpu_temps(&te, &tp, &tg, &tl);
    }
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%d,%d,%d,%u", te, tp, tg, tl);
    if (n <= 0) {
        return EINVAL;
    }
    return SYSCTL_OUT(req, buf, (size_t)(n + 1));
}

static int
baldur_sysctl_cpu SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    uint32_t mhz0 = 0u, mhz1 = 0u, therm = 0u, changes = 0u;
    uint64_t boosts = 0u;
    if (baldur_cpu_diag != NULL) {
        baldur_cpu_diag(NULL, NULL, NULL, NULL, &mhz0, &mhz1, &therm, &boosts, &changes);
    }
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%u,%u,%llu,%u",
                     mhz0, mhz1, (unsigned long long)boosts, changes);
    if (n <= 0) {
        return EINVAL;
    }
    return SYSCTL_OUT(req, buf, (size_t)(n + 1));
}

static int
baldur_sysctl_brightness SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    int val = (baldur_backlight_get_pct != NULL) ? baldur_backlight_get_pct() : 50;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) {
        return err;
    }
    if (val < 0) val = 0;
    if (val > 100) val = 100;
    if (baldur_backlight_set_pct != NULL) {
        (void)baldur_backlight_set_pct(val);
    }
    return 0;
}

static int
baldur_sysctl_rotate SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    int val = (baldur_gop_get_rotate != NULL) ? (int)baldur_gop_get_rotate() : 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) {
        return err;
    }
    if (val != 0 && val != 90 && val != 180 && val != 270) {
        return EINVAL;
    }
    /* IOMFB/WindowServer still publishes a single fixed mode (3040x1904 landscape from
     * baldur-rotate=90). The GOP scanout copy can only rotate 90<->270 in place; asking
     * for 0/180 would need a 1904x3040 surface that WindowServer never submits, so the
     * frame is refused and the screen freezes. Reject cross-class angles until the
     * display publishes both timing modes. */
    if (baldur_gop_get_rotate != NULL) {
        int cur = (int)baldur_gop_get_rotate();
        int cur_landscape = (cur == 90 || cur == 270);
        int new_landscape = (val == 90 || val == 270);
        if (cur_landscape != new_landscape) {
            return ENOTSUP;
        }
    }
    if (baldur_gop_set_rotate != NULL) {
        baldur_gop_set_rotate((unsigned)val);
    }
    if (baldur_touch_set_rotate != NULL) {
        baldur_touch_set_rotate((uint32_t)val);
    }
    return 0;
}

static int
baldur_sysctl_soft_blank SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    int val = (baldur_gop_is_soft_blank != NULL) ? baldur_gop_is_soft_blank() : 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) {
        return err;
    }
    if (baldur_gop_set_soft_blank != NULL) {
        baldur_gop_set_soft_blank(val ? 1 : 0);
    }
    return 0;
}

static int
baldur_sysctl_power SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) {
        return err;
    }
    if (val < 1 || val > 4) {
        return EINVAL;
    }
    if (baldur_power_action != NULL) {
        return baldur_power_action(val) == 0 ? 0 : EIO;
    }
    return ENODEV;
}

static int
baldur_sysctl_key SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) {
        return err;
    }
    if (val == 1 && baldur_kbd_key != NULL) {
        (void)baldur_kbd_key(0x3eu, 0x0cu); /* Opt+Cmd+F5 */
    } else if (val == 2 && baldur_kbd_key != NULL) {
        (void)baldur_kbd_key(0x2cu, 0x08u); /* Cmd+Space */
    } else if (val == 3 && baldur_kbd_consumer != NULL) {
        (void)baldur_kbd_consumer(0x01u);   /* Vol Up */
    } else if (val == 4 && baldur_kbd_consumer != NULL) {
        (void)baldur_kbd_consumer(0x02u);   /* Vol Down */
    } else if (val == 5 && baldur_kbd_consumer != NULL) {
        (void)baldur_kbd_consumer(0x04u);   /* Mute */
    } else if (val >= 0x10000 && baldur_kbd_key != NULL) {
        uint32_t uval = (uint32_t)val;
        uint8_t usage = (uint8_t)(uval & 0xffu);
        uint8_t mods = (uint8_t)((uval >> 8) & 0xffu);
        (void)baldur_kbd_key(usage, mods);
    } else {
        return EINVAL;
    }
    return 0;
}

static struct sysctl_oid gOidTemp;
static struct sysctl_oid gOidCpu;
static struct sysctl_oid gOidBrightness;
static struct sysctl_oid gOidRotate;
static struct sysctl_oid gOidSoftBlank;
static struct sysctl_oid gOidPower;
static struct sysctl_oid gOidKey;
static volatile uint32_t gSysctlsRegistered = 0u;

static void
register_one_oid(struct sysctl_oid *oid, const char *name, unsigned int kind,
                 sysctl_handler_t handler, const char *fmt, const char *descr)
{
    bzero(oid, sizeof(*oid));
    oid->oid_parent = &sysctl__machdep_children;
    oid->oid_number = OID_AUTO;
    oid->oid_kind = kind | CTLFLAG_LOCKED | CTLFLAG_OID2;
    oid->oid_name = name;
    oid->oid_handler = handler;
    oid->oid_fmt = fmt;
    oid->oid_descr = descr;
    oid->oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(oid);
}

void
baldur_control_sysctls_init(void)
{
    if (__atomic_exchange_n(&gSysctlsRegistered, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    register_one_oid(&gOidTemp, "baldur_temp", CTLTYPE_STRING | CTLFLAG_RD,
                     baldur_sysctl_temp, "A", "SM8850P TSENS cpuE,cpuP,gpu,thermLvl");
    register_one_oid(&gOidCpu, "baldur_cpu", CTLTYPE_STRING | CTLFLAG_RD,
                     baldur_sysctl_cpu, "A", "SM8850P SCMI mhz0,mhz1,boosts,changes");
    register_one_oid(&gOidBrightness, "baldur_brightness", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
                     baldur_sysctl_brightness, "I", "AW99706A backlight percentage (0..100)");
    register_one_oid(&gOidRotate, "baldur_rotate", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
                     baldur_sysctl_rotate, "I", "Dynamic display+touch rotation (0/90/180/270)");
    register_one_oid(&gOidSoftBlank, "baldur_soft_blank", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
                     baldur_sysctl_soft_blank, "I", "Display soft blank + backlight off (0/1)");
    register_one_oid(&gOidPower, "baldur_power", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
                     baldur_sysctl_power, "I", "Power action: 1=reboot 2=fastboot 3=edl9008 4=poweroff");
    register_one_oid(&gOidKey, "baldur_key", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
                     baldur_sysctl_key, "I", "Hardware HID key injection");
    printf("BALDUR Services: registered 7 machdep.baldur_* control/telemetry sysctls\n");
}
