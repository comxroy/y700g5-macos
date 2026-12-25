// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR (TB323FU / SM8850P) Userspace Control & Telemetry sysctl bridge.
//
// Registers runtime machdep.baldur_* sysctls (CTLFLAG_ANYBODY so non-root
// Y700Control.app can read live SM8850P temps/clocks and adjust brightness,
// 4-way rotation, soft-blank, HID key combos, and 1-click OS switch).

#include <libkern/libkern.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
extern "C" {
SYSCTL_DECL(_machdep);
}

extern "C" {
void baldur_cpu_temps(int32_t *out_e, int32_t *out_p, int32_t *out_g, uint32_t *out_therm)
    __attribute__((weak_import));
void baldur_cpu_diag(uint32_t *out_mode, uint32_t *out_ready,
                     int32_t *out_m0, int32_t *out_m1,
                     uint32_t *out_mhz0, uint32_t *out_mhz1,
                     uint32_t *out_therm, uint64_t *out_boosts,
                     uint32_t *out_changes) __attribute__((weak_import));
int baldur_backlight_get_pct(void) __attribute__((weak_import));
int baldur_backlight_set_pct(int pct) __attribute__((weak_import));
unsigned baldur_gop_get_rotate(void) __attribute__((weak_import));
void baldur_gop_set_rotate(unsigned rot) __attribute__((weak_import));
void baldur_touch_set_rotate(uint32_t deg) __attribute__((weak_import));
int baldur_gop_is_soft_blank(void) __attribute__((weak_import));
void baldur_gop_set_soft_blank(int blank) __attribute__((weak_import));
int baldur_power_action(int action) __attribute__((weak_import));
int baldur_kbd_key(uint8_t usage, uint8_t mods) __attribute__((weak_import));
int baldur_kbd_consumer(uint8_t bit) __attribute__((weak_import));
}

namespace {

int sysctlTempHandler SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int32_t te = -9999, tp = -9999, tg = -9999;
    uint32_t tl = 0u;
    if (&baldur_cpu_temps != nullptr) {
        baldur_cpu_temps(&te, &tp, &tg, &tl);
    }
    char buf[64];
    const int n = snprintf(buf, sizeof(buf), "%d,%d,%d,%u", te, tp, tg, tl);
    if (n <= 0) return EINVAL;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n + 1));
}

int sysctlCpuHandler SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    uint32_t mhz0 = 0u, mhz1 = 0u, therm = 0u, changes = 0u;
    uint64_t boosts = 0u;
    if (&baldur_cpu_diag != nullptr) {
        baldur_cpu_diag(nullptr, nullptr, nullptr, nullptr, &mhz0, &mhz1, &therm, &boosts, &changes);
    }
    char buf[64];
    const int n = snprintf(buf, sizeof(buf), "%u,%u,%llu,%u",
                           mhz0, mhz1, static_cast<unsigned long long>(boosts), changes);
    if (n <= 0) return EINVAL;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n + 1));
}

int sysctlBrightnessHandler SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (&baldur_backlight_get_pct != nullptr) ? baldur_backlight_get_pct() : 50;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0) val = 0;
    if (val > 100) val = 100;
    if (&baldur_backlight_set_pct != nullptr) {
        (void)baldur_backlight_set_pct(val);
    }
    return 0;
}

int sysctlRotateHandler SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (&baldur_gop_get_rotate != nullptr) ? static_cast<int>(baldur_gop_get_rotate()) : 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 0 && val != 90 && val != 180 && val != 270) {
        return EINVAL;
    }
    if (&baldur_gop_set_rotate != nullptr) {
        baldur_gop_set_rotate(static_cast<unsigned>(val));
    }
    if (&baldur_touch_set_rotate != nullptr) {
        baldur_touch_set_rotate(static_cast<uint32_t>(val));
    }
    return 0;
}

int sysctlSoftBlankHandler SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (&baldur_gop_is_soft_blank != nullptr) ? baldur_gop_is_soft_blank() : 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (&baldur_gop_set_soft_blank != nullptr) {
        baldur_gop_set_soft_blank(val ? 1 : 0);
    }
    return 0;
}

int sysctlPowerHandler SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 1 || val > 4) return EINVAL;
    if (&baldur_power_action != nullptr) {
        return baldur_power_action(val) == 0 ? 0 : EIO;
    }
    return ENODEV;
}

int sysctlKeyHandler SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    // Encoded as (mods << 8) | hid_usage, or special 1..8 presets.
    if (val == 1 && &baldur_kbd_key != nullptr) {
        (void)baldur_kbd_key(0x3eu, 0x0cu); // Opt+Cmd+F5 (Accessibility Keyboard)
    } else if (val == 2 && &baldur_kbd_key != nullptr) {
        (void)baldur_kbd_key(0x2cu, 0x08u); // Cmd+Space (Spotlight)
    } else if (val == 3 && &baldur_kbd_consumer != nullptr) {
        (void)baldur_kbd_consumer(0x01u);   // Vol Up
    } else if (val == 4 && &baldur_kbd_consumer != nullptr) {
        (void)baldur_kbd_consumer(0x02u);   // Vol Down
    } else if (val == 5 && &baldur_kbd_consumer != nullptr) {
        (void)baldur_kbd_consumer(0x04u);   // Mute
    } else if (val >= 0x10000 && &baldur_kbd_key != nullptr) {
        const uint32_t uval = static_cast<uint32_t>(val);
        const uint8_t usage = static_cast<uint8_t>(uval & 0xffu);
        const uint8_t mods = static_cast<uint8_t>((uval >> 8) & 0xffu);
        (void)baldur_kbd_key(usage, mods);
    } else {
        return EINVAL;
    }
    return 0;
}

struct sysctl_oid gOidTemp;
struct sysctl_oid gOidCpu;
struct sysctl_oid gOidBrightness;
struct sysctl_oid gOidRotate;
struct sysctl_oid gOidSoftBlank;
struct sysctl_oid gOidPower;
struct sysctl_oid gOidKey;
volatile uint32_t gSysctlsRegistered = 0u;

void registerOne(struct sysctl_oid *oid, const char *name, uint32_t kind,
                 sysctl_handler_t handler, const char *fmt, const char *descr) {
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

}  // namespace

extern "C" void baldur_control_sysctls_init(void)
{
    if (__atomic_exchange_n(&gSysctlsRegistered, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    registerOne(&gOidTemp, "baldur_temp", CTLTYPE_STRING | CTLFLAG_RD,
                sysctlTempHandler, "A", "SM8850P TSENS cpuE,cpuP,gpu,thermLvl");
    registerOne(&gOidCpu, "baldur_cpu", CTLTYPE_STRING | CTLFLAG_RD,
                sysctlCpuHandler, "A", "SM8850P SCMI mhz0,mhz1,boosts,changes");
    registerOne(&gOidBrightness, "baldur_brightness", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
                sysctlBrightnessHandler, "I", "AW99706A backlight percentage (0..100)");
    registerOne(&gOidRotate, "baldur_rotate", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
                sysctlRotateHandler, "I", "Dynamic display+touch rotation (0/90/180/270)");
    registerOne(&gOidSoftBlank, "baldur_soft_blank", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
                sysctlSoftBlankHandler, "I", "Display soft blank + backlight off (0/1)");
    registerOne(&gOidPower, "baldur_power", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
                sysctlPowerHandler, "I", "Power action: 1=reboot 2=fastboot 3=edl9008 4=poweroff");
    registerOne(&gOidKey, "baldur_key", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY,
                sysctlKeyHandler, "I", "Hardware HID key injection");
    printf("BALDUR Services: registered 7 machdep.baldur_* control/telemetry sysctls\n");
}
