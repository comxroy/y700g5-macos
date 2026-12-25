// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR (TB323FU / SM8850P) Virtual HID Keyboard + Consumer Control + Hardware Buttons.
//   - Virtual HID Keyboard (VID 0x1af4, PID 0x5055, Report ID 1 = 8-byte Boot Keyboard,
//     Report ID 2 = 2-byte Consumer Control) driven via COM5 (`type`, `typeraw`, `key`)
//     and hardware buttons.
//   - Read-only SM8850P hardware buttons (100% matched to baldur-keys.dtsi + sm8850.dtsi):
//       * Volume Up   : TLMM GPIO 101 (0x0f165000, active low)
//       * Volume Down : PMK8850 SID 0 pon_hlos@1300 RT_STS 0x1310 bit 6 (RESIN_N_SET)
//       * Power Key   : PMK8850 SID 0 pon_hlos@1300 RT_STS 0x1310 bit 7 (KPDPWR_N_SET)
//     via SPMI Arbiter v8 read-only observer (0x0c400000 / 0x0c403000 / 0x0c42a000 / 0x0c4c0000).
//   - Tablet ergonomics:
//       * Vol+ alone          -> Consumer Volume Increment (0xE9)
//       * Vol- alone          -> Consumer Volume Decrement (0xEA)
//       * Vol+ & Vol- chord   -> Option+Command+F5 (toggle macOS Accessibility Shortcuts / Virtual Keyboard)
//       * Power short press   -> safe display soft-blank / instant wake (never triggers PMIC reset)
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "BaldurHidDevice.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" int baldur_gop_toggle_soft_blank(void) __attribute__((weak_import));
extern "C" void baldur_gop_set_soft_blank(int blank) __attribute__((weak_import));
extern "C" int baldur_gop_is_soft_blank(void) __attribute__((weak_import));
extern "C" void baldur_cpu_input_boost(void) __attribute__((weak_import));

namespace {

constexpr uint32_t kKbdVendorId = 0x1af4u;
constexpr uint32_t kKbdProductId = 0x5055u;
constexpr uint32_t kKbdLocationId = 0x42444b00u;

constexpr uint8_t kReportIdKbd = 1u;
constexpr uint8_t kReportIdCons = 2u;

// Standard HID 1.11 Boot Keyboard (Report ID 1: 8 bytes) + Consumer Control (Report ID 2: 2 bytes).
constexpr uint8_t kKbdConsDescriptor[] = {
    // Collection 1: Generic Desktop / Keyboard (Report ID 1 -> 8 bytes payload)
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xa1, 0x01,        // Collection (Application)
    0x85, kReportIdKbd,//   Report ID (1)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0xe0,        //   Usage Minimum (224: Left Control)
    0x29, 0xe7,        //   Usage Maximum (231: Right GUI)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x08,        //   Report Count (8)
    0x81, 0x02,        //   Input (Data, Variable, Absolute) - Modifiers
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x08,        //   Report Size (8)
    0x81, 0x03,        //   Input (Constant, Variable, Absolute) - Reserved
    0x95, 0x06,        //   Report Count (6)
    0x75, 0x08,        //   Report Size (8)
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xe7, 0x00,  //   Logical Maximum (231)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,        //   Usage Minimum (0)
    0x29, 0xe7,        //   Usage Maximum (231)
    0x81, 0x00,        //   Input (Data, Array, Absolute) - 6 Keycodes
    0xc0,              // End Collection

    // Collection 2: Consumer Control (Report ID 2 -> 2 bytes payload)
    0x05, 0x0c,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xa1, 0x01,        // Collection (Application)
    0x85, kReportIdCons,//  Report ID (2)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x03,        //   Report Count (3)
    0x09, 0xe9,        //   Usage (Volume Increment)
    0x09, 0xea,        //   Usage (Volume Decrement)
    0x09, 0xe2,        //   Usage (Mute)
    0x81, 0x02,        //   Input (Data, Variable, Absolute)
    0x95, 0x0d,        //   Report Count (13)
    0x75, 0x01,        //   Report Size (1)
    0x81, 0x03,        //   Input (Constant, Variable, Absolute)
    0xc0               // End Collection
};

struct KbdEvent {
    uint8_t kind;   // 1 = keyboard key tap, 2 = consumer tap
    uint8_t usage;  // HID keyboard usage OR consumer bitmask
    uint8_t mods;   // HID modifier mask (bit0=LCtrl, bit1=LShift, bit2=LAlt, bit3=LGui)
    uint8_t pad;
};

constexpr unsigned kQueueCap = 256u;
KbdEvent gQueue[kQueueCap];
volatile uint32_t gQueueHead = 0;
volatile uint32_t gQueueTail = 0;
volatile uint32_t gQueueLock = 0;

volatile uint32_t gKbdStarted = 0;
volatile uint32_t gKbdReady = 0;
volatile uint32_t gBtnLive = 0;
volatile uint32_t gRawBtnMask = 0;
volatile uint64_t gKeysSent = 0;
volatile uint64_t gBtnsSent = 0;

inline void lockQueue()
{
    while (__atomic_exchange_n(&gQueueLock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
}

inline void unlockQueue()
{
    __atomic_store_n(&gQueueLock, 0u, __ATOMIC_RELEASE);
}

bool enqueueEvent(uint8_t kind, uint8_t usage, uint8_t mods)
{
    lockQueue();
    const uint32_t head = gQueueHead;
    const uint32_t next = (head + 1u) % kQueueCap;
    if (next == gQueueTail) {
        unlockQueue();
        return false;
    }
    gQueue[head] = KbdEvent{kind, usage, mods, 0u};
    gQueueHead = next;
    unlockQueue();
    return true;
}

bool dequeueEvent(KbdEvent &out)
{
    lockQueue();
    const uint32_t tail = gQueueTail;
    if (tail == gQueueHead) {
        unlockQueue();
        return false;
    }
    out = gQueue[tail];
    gQueueTail = (tail + 1u) % kQueueCap;
    unlockQueue();
    return true;
}

bool asciiToHid(char ch, uint8_t &usage, uint8_t &mods)
{
    mods = 0u;
    if (ch >= 'a' && ch <= 'z') {
        usage = static_cast<uint8_t>(0x04u + (ch - 'a'));
        return true;
    }
    if (ch >= 'A' && ch <= 'Z') {
        usage = static_cast<uint8_t>(0x04u + (ch - 'A'));
        mods = 0x02u;  // Left Shift
        return true;
    }
    if (ch >= '1' && ch <= '9') {
        usage = static_cast<uint8_t>(0x1eu + (ch - '1'));
        return true;
    }
    switch (ch) {
    case '0': usage = 0x27u; return true;
    case '\n': case '\r': usage = 0x28u; return true;
    case '\b': usage = 0x2au; return true;
    case '\t': usage = 0x2bu; return true;
    case ' ':  usage = 0x2cu; return true;
    case '-':  usage = 0x2du; return true;
    case '_':  usage = 0x2du; mods = 0x02u; return true;
    case '=':  usage = 0x2eu; return true;
    case '+':  usage = 0x2eu; mods = 0x02u; return true;
    case '[':  usage = 0x2fu; return true;
    case '{':  usage = 0x2fu; mods = 0x02u; return true;
    case ']':  usage = 0x30u; return true;
    case '}':  usage = 0x30u; mods = 0x02u; return true;
    case '\\': usage = 0x31u; return true;
    case '|':  usage = 0x31u; mods = 0x02u; return true;
    case ';':  usage = 0x33u; return true;
    case ':':  usage = 0x33u; mods = 0x02u; return true;
    case '\'': usage = 0x34u; return true;
    case '"':  usage = 0x34u; mods = 0x02u; return true;
    case '`':  usage = 0x35u; return true;
    case '~':  usage = 0x35u; mods = 0x02u; return true;
    case ',':  usage = 0x36u; return true;
    case '<':  usage = 0x36u; mods = 0x02u; return true;
    case '.':  usage = 0x37u; return true;
    case '>':  usage = 0x37u; mods = 0x02u; return true;
    case '/':  usage = 0x38u; return true;
    case '?':  usage = 0x38u; mods = 0x02u; return true;
    case '!':  usage = 0x1eu; mods = 0x02u; return true;
    case '@':  usage = 0x1fu; mods = 0x02u; return true;
    case '#':  usage = 0x20u; mods = 0x02u; return true;
    case '$':  usage = 0x21u; mods = 0x02u; return true;
    case '%':  usage = 0x22u; mods = 0x02u; return true;
    case '^':  usage = 0x23u; mods = 0x02u; return true;
    case '&':  usage = 0x24u; mods = 0x02u; return true;
    case '*':  usage = 0x25u; mods = 0x02u; return true;
    case '(':  usage = 0x26u; mods = 0x02u; return true;
    case ')':  usage = 0x27u; mods = 0x02u; return true;
    default:   return false;
    }
}

uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

// ---- SM8850P Read-Only SPMI Arbiter v8 Observer + TLMM GPIO 101 ----
constexpr uint64_t kSpmiCorePa = 0x0c400000ull;
constexpr uint64_t kSpmiMapPa  = 0x0c403000ull;
constexpr uint64_t kSpmiOwnPa  = 0x0c42a000ull;
constexpr uint64_t kSpmiObsPa  = 0x0c4c0000ull;
constexpr uint64_t kVolUpGpioPa = 0x0f165000ull;  // TLMM base 0x0f100000 + 101 * 0x1000
constexpr uint16_t kPonPpid = 0x013u;             // PMK8850 SID 0, pon_hlos@1300
constexpr uint8_t  kPonRtSts = 0x10u;
constexpr uint8_t  kPonPwrBit = 0x80u;
constexpr uint8_t  kPonResinBit = 0x40u;
constexpr uint16_t kNoApid = 0xffffu;

vm_offset_t gSpmiCore = 0, gSpmiMap = 0, gSpmiOwn = 0, gSpmiObs = 0, gVolUpVa = 0;
uint16_t gPonApid = kNoApid;

inline uint32_t mmRd(vm_offset_t base, uint32_t off)
{
    const uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

bool spmiReadByte(uint16_t apid, uint8_t reg, uint8_t &out)
{
    if (!gSpmiObs || apid == kNoApid) {
        return false;
    }
    const uint32_t off = 0x20u * static_cast<uint32_t>(apid);
    const uint32_t cmd = (1u << 27) | (static_cast<uint32_t>(reg) << 4);  // EXT_READL, 1 byte
    __asm__ volatile("dmb oshst" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(gSpmiObs + off) = cmd;
    __asm__ volatile("dsb osh" ::: "memory");
    for (unsigned i = 0; i < 1000u; ++i) {
        const uint32_t st = mmRd(gSpmiObs, off + 0x08u);
        if (st & 1u) {
            if (st & 0x0eu) {
                return false;
            }
            out = static_cast<uint8_t>(mmRd(gSpmiObs, off + 0x18u));
            return true;
        }
        IODelay(1);
    }
    return false;
}

void initHardwareButtons()
{
    uint32_t enabled = 1u;
    PE_parse_boot_argn("baldur-buttons", &enabled, sizeof(enabled));
    if (!enabled) {
        printf("BALDUR Buttons: disabled via baldur-buttons=0\n");
        return;
    }

    gVolUpVa = ml_io_map(static_cast<vm_offset_t>(kVolUpGpioPa), 0x1000u);
    if (gVolUpVa) {
        const uint32_t ctl = mmRd(gVolUpVa, 0x0u);
        if ((ctl & 0x3cu) != 0u || (ctl & 0x200u) != 0u) {
            printf("BALDUR Buttons: gpio101 ctl=%#x not GPIO input; vol+ disabled\n", ctl);
            gVolUpVa = 0;
        }
    }
    gSpmiCore = ml_io_map(static_cast<vm_offset_t>(kSpmiCorePa), 0x1000u);
    gSpmiMap  = ml_io_map(static_cast<vm_offset_t>(kSpmiMapPa),  0x8000u);
    gSpmiOwn  = ml_io_map(static_cast<vm_offset_t>(kSpmiOwnPa),  0x8000u);
    gSpmiObs  = ml_io_map(static_cast<vm_offset_t>(kSpmiObsPa),  0x40000u);

    if (gSpmiCore && gSpmiMap && gSpmiOwn && gSpmiObs) {
        const uint32_t ver = mmRd(gSpmiCore, 0x0u);
        const uint32_t count = mmRd(gSpmiCore, 0x4u) & 0x1fffu;
        const uint32_t maxApids = (ver >= 0x80000000u && count > 0u && count <= 8192u) ? count : 0u;
        uint16_t found = kNoApid;
        unsigned foundOwner = 7u;
        for (uint32_t i = 0; i < maxApids; ++i) {
            const uint32_t m = mmRd(gSpmiMap, 4u * i);
            if (!m || (m & 0x1fffu) != kPonPpid) {
                continue;
            }
            const unsigned owner = mmRd(gSpmiOwn, 4u * i) & 7u;
            if (found == kNoApid || owner == 0u) {
                found = static_cast<uint16_t>(i);
                foundOwner = owner;
                if (owner == 0u) {
                    break;
                }
            }
        }
        if (found != kNoApid) {
            uint8_t rt = 0;
            if (spmiReadByte(found, kPonRtSts, rt)) {
                gPonApid = found;
                printf("BALDUR Buttons: SPMI v%#x pon_hlos apid=%u owner=%u rt=%#x volup_va=%p\n",
                       ver, (unsigned)found, foundOwner, (unsigned)rt, (void *)gVolUpVa);
            } else {
                printf("BALDUR Buttons: SPMI pon_hlos apid=%u read failed\n", (unsigned)found);
            }
        } else {
            printf("BALDUR Buttons: SPMI pon_hlos PPID 0x13 not found (ver=%#x)\n", ver);
        }
    }

    if (gVolUpVa || gPonApid != kNoApid) {
        __atomic_store_n(&gBtnLive, 1u, __ATOMIC_RELEASE);
    }
}

uint32_t sampleRawButtons()
{
    uint32_t mask = 0u;
    if (gVolUpVa) {
        // GPIO 101 active low (offset 0x04 = GPIO_IN_OUT, bit 0 = input)
        if ((mmRd(gVolUpVa, 0x04u) & 1u) == 0u) {
            mask |= (1u << 1);  // bit 1 = Vol+
        }
    }
    if (gPonApid != kNoApid) {
        uint8_t rt = 0;
        if (spmiReadByte(gPonApid, kPonRtSts, rt)) {
            if (rt & kPonPwrBit)   mask |= (1u << 0);  // bit 0 = Power
            if (rt & kPonResinBit) mask |= (1u << 2);  // bit 2 = Vol-
        }
    }
    __atomic_store_n(&gRawBtnMask, mask, __ATOMIC_RELEASE);
    return mask;
}

void sendKbdReport(IOService *hidDev, IOBufferMemoryDescriptor *desc, uint8_t *buf,
                   uint8_t mods, uint8_t usage)
{
    buf[0] = kReportIdKbd;
    buf[1] = mods;
    buf[2] = 0u;
    buf[3] = usage;
    buf[4] = 0u;
    buf[5] = 0u;
    buf[6] = 0u;
    buf[7] = 0u;
    buf[8] = 0u;
    (void)baldur_hid_handle_report(hidDev, desc, 0u, 0u);
}

void sendConsReport(IOService *hidDev, IOBufferMemoryDescriptor *desc, uint8_t *buf, uint8_t bits)
{
    buf[0] = kReportIdCons;
    buf[1] = bits;
    buf[2] = 0u;
    (void)baldur_hid_handle_report(hidDev, desc, 0u, 0u);
}

void kbdButtonsWorker(void *, wait_result_t)
{
    // Wait briefly for IOResources + IOHIDFamily to be ready (same timing as BaldurTouch).
    IOService *resources = nullptr;
    for (unsigned i = 0; i < 120u; ++i) {
        resources = IOService::getResourceService();
        if (resources && baldur_hid_ensure_ready()) {
            break;
        }
        IOSleep(250);
    }
    if (!resources || !baldur_hid_ensure_ready()) {
        printf("BALDUR VirtualKbd: IOResources/IOHIDFamily not ready\n");
        return;
    }

    BaldurHidConfig cfg = {};
    cfg.transport = "Virtual";
    cfg.manufacturer = "Baldur";
    cfg.product = "BALDUR Virtual Keyboard";
    cfg.vendorId = kKbdVendorId;
    cfg.productId = kKbdProductId;
    cfg.locationId = kKbdLocationId;
    cfg.primaryUsagePage = 0x01u;
    cfg.primaryUsage = 0x06u;
    cfg.reportDescriptor = kKbdConsDescriptor;
    cfg.reportDescriptorLen = static_cast<uint32_t>(sizeof(kKbdConsDescriptor));
    cfg.digitizer = false;
    cfg.displayUuid = nullptr;

    IOService *hidDev = baldur_hid_create_device(resources, &cfg);
    if (!hidDev) {
        printf("BALDUR VirtualKbd: create device failed\n");
        return;
    }

    IOBufferMemoryDescriptor *kbdDesc = IOBufferMemoryDescriptor::withCapacity(9u, kIODirectionNone);
    IOBufferMemoryDescriptor *consDesc = IOBufferMemoryDescriptor::withCapacity(3u, kIODirectionNone);
    if (!kbdDesc || !consDesc) {
        printf("BALDUR VirtualKbd: report buffer alloc failed\n");
        OSSafeReleaseNULL(kbdDesc);
        OSSafeReleaseNULL(consDesc);
        return;
    }
    kbdDesc->setLength(9u);
    consDesc->setLength(3u);
    uint8_t *kbdBuf = static_cast<uint8_t *>(kbdDesc->getBytesNoCopy());
    uint8_t *consBuf = static_cast<uint8_t *>(consDesc->getBytesNoCopy());
    memset(kbdBuf, 0, 9u);
    memset(consBuf, 0, 3u);

    __atomic_store_n(&gKbdReady, 1u, __ATOMIC_RELEASE);
    printf("BALDUR VirtualKbd: active (vid=0x%x pid=0x%x)\n", kKbdVendorId, kKbdProductId);

    initHardwareButtons();

    uint32_t prevRaw = 0u;
    uint32_t stableMask = 0u;
    uint64_t rawChangedMs = 0u;
    uint64_t pwrDownMs = 0u;
    uint64_t volRepeatMs = 0u;
    bool chordConsumed = false;

    for (;;) {
        // 1. Drain any pending virtual keyboard / consumer events from COM5 or buttons.
        bool didWork = false;
        KbdEvent ev;
        while (dequeueEvent(ev)) {
            didWork = true;
            if (baldur_cpu_input_boost) {
                baldur_cpu_input_boost();
            }
            if (ev.kind == 1u) {
                sendKbdReport(hidDev, kbdDesc, kbdBuf, ev.mods, ev.usage);
                IOSleep(14);
                sendKbdReport(hidDev, kbdDesc, kbdBuf, 0u, 0u);
                IOSleep(14);
                __atomic_add_fetch(&gKeysSent, 1ull, __ATOMIC_RELAXED);
            } else if (ev.kind == 2u) {
                sendConsReport(hidDev, consDesc, consBuf, ev.usage);
                IOSleep(25);
                sendConsReport(hidDev, consDesc, consBuf, 0u);
                IOSleep(15);
                __atomic_add_fetch(&gBtnsSent, 1ull, __ATOMIC_RELAXED);
            }
        }

        // 2. Sample SM8850P hardware buttons (read-only, debounced 40 ms).
        if (__atomic_load_n(&gBtnLive, __ATOMIC_ACQUIRE)) {
            const uint64_t now = nowMs();
            const uint32_t raw = sampleRawButtons();
            if (raw != prevRaw) {
                prevRaw = raw;
                rawChangedMs = now;
            } else if (raw != stableMask && (now - rawChangedMs) >= 40u) {
                const uint32_t prevStable = stableMask;
                stableMask = raw;

                const bool pwrWas = (prevStable & 1u) != 0u;
                const bool pwrNow = (stableMask & 1u) != 0u;
                const bool vupNow = (stableMask & 2u) != 0u;
                const bool vdnNow = (stableMask & 4u) != 0u;

                if (vupNow && vdnNow) {
                    // Vol+ & Vol- chord -> Option+Command+F5 (Accessibility Shortcuts / Virtual Keyboard)
                    chordConsumed = true;
                    (void)enqueueEvent(1u, 0x3eu, 0x0cu);
                    printf("BALDUR Buttons: Vol+Vol- chord -> Opt+Cmd+F5 (Accessibility Keyboard)\n");
                } else if (!vupNow && !vdnNow) {
                    chordConsumed = false;
                    volRepeatMs = 0u;
                } else if (!chordConsumed) {
                    if (vupNow && !(prevStable & 2u)) {
                        (void)enqueueEvent(2u, 0x01u, 0u);
                        volRepeatMs = now + 350u;
                    } else if (vdnNow && !(prevStable & 4u)) {
                        (void)enqueueEvent(2u, 0x02u, 0u);
                        volRepeatMs = now + 350u;
                    }
                }

                if (pwrNow && !pwrWas) {
                    pwrDownMs = now;
                } else if (!pwrNow && pwrWas) {
                    const uint64_t held = now - pwrDownMs;
                    if (held >= 40u && held < 900u && baldur_gop_toggle_soft_blank) {
                        const int blanked = baldur_gop_toggle_soft_blank();
                        printf("BALDUR Buttons: power short-press (%llums) -> soft_blank=%d\n",
                               (unsigned long long)held, blanked);
                        if (!blanked) {
                            // Wake WindowServer immediately with harmless Shift tap.
                            (void)enqueueEvent(1u, 0xe1u, 0u);
                        }
                    }
                }
            } else if (!chordConsumed && volRepeatMs && now >= volRepeatMs) {
                if ((stableMask & 6u) == 2u) {
                    (void)enqueueEvent(2u, 0x01u, 0u);
                    volRepeatMs = now + 150u;
                } else if ((stableMask & 6u) == 4u) {
                    (void)enqueueEvent(2u, 0x02u, 0u);
                    volRepeatMs = now + 150u;
                }
            }
        }

        if (!didWork) {
            IOSleep(25);
        }
    }
}

}  // namespace

extern "C" void baldur_kbd_buttons_start(void)
{
    uint32_t enabled = 1u;
    PE_parse_boot_argn("baldur-kbd", &enabled, sizeof(enabled));
    if (!enabled) {
        return;
    }
    if (__atomic_exchange_n(&gKbdStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(kbdButtonsWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("BALDUR VirtualKbd: worker launched\n");
    }
}

extern "C" int baldur_kbd_type(const char *ascii, int send_enter)
{
    if (!__atomic_load_n(&gKbdReady, __ATOMIC_ACQUIRE)) {
        return -1;
    }
    if (!ascii) {
        return -2;
    }
    int queued = 0;
    for (const char *p = ascii; *p; ++p) {
        uint8_t usage = 0u, mods = 0u;
        if (!asciiToHid(*p, usage, mods)) {
            continue;
        }
        if (!enqueueEvent(1u, usage, mods)) {
            break;
        }
        ++queued;
    }
    if (send_enter) {
        if (enqueueEvent(1u, 0x28u, 0u)) {
            ++queued;
        }
    }
    return queued;
}

extern "C" int baldur_kbd_key(uint8_t usage, uint8_t mods)
{
    if (!__atomic_load_n(&gKbdReady, __ATOMIC_ACQUIRE)) {
        return -1;
    }
    return enqueueEvent(1u, usage, mods) ? 0 : -2;
}

extern "C" int baldur_kbd_consumer(uint8_t bits)
{
    if (!__atomic_load_n(&gKbdReady, __ATOMIC_ACQUIRE)) {
        return -1;
    }
    return enqueueEvent(2u, bits, 0u) ? 0 : -2;
}

extern "C" void baldur_kbd_diag(uint32_t *out_ready, uint32_t *out_btn_live,
                                uint64_t *out_keys, uint64_t *out_btns,
                                uint32_t *out_raw_mask)
{
    if (out_ready) *out_ready = __atomic_load_n(&gKbdReady, __ATOMIC_ACQUIRE);
    if (out_btn_live) *out_btn_live = __atomic_load_n(&gBtnLive, __ATOMIC_ACQUIRE);
    if (out_keys) *out_keys = __atomic_load_n(&gKeysSent, __ATOMIC_RELAXED);
    if (out_btns) *out_btns = __atomic_load_n(&gBtnsSent, __ATOMIC_RELAXED);
    if (out_raw_mask) *out_raw_mask = __atomic_load_n(&gRawBtnMask, __ATOMIC_RELAXED);
}
