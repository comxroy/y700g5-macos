// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR (Lenovo Legion Tab Y700 Gen 5, TB323FU / SM8850P) Hardware Backlight +
// Native macOS 27.3 CoreBrightness / Control Center Integration.
//
// Hardware truth (baldur-backlight.dtsi + vendor_boot_a.img FDT + Linux gcc-kaanapali.c):
//   - Controller: Awinic AW99706A LED backlight driver on QUP2 SE4 (i2c12) @ 7-bit 0x76
//   - QUP2 SE4 MMIO: 0x00890000 (0x4000 B), QUP2 wrapper: 0x008c0000 (0x2000 B)
//   - GCC vote (0x00100000 + 0x52010): bits 0|1|2|3|8 (0x10f):
//       wrap2_core(0x232a0), wrap_2_s_ahb(0x2329c), wrap_2_m_ahb(0x23298),
//       wrap2_core_2x(0x232b4), wrap2_s4(0x1e4f4, rcgr 0x1e504)
//   - AW99706A brightness registers (12-bit 0..4095, ABL leaves CFG0/1/2/6/init-regs active):
//       CFG4 (0x04) = BRT_MSB [3:0] = (raw >> 8) & 0x0f
//       CFG5 (0x05) = BRT_LSB [7:0] = raw & 0xff
//   - Control Center: BaldurBacklight subclasses live prelinked AppleARMBacklight (size 0x368)
//     via runtime OSMetaClass resolution (zero static kext symbols), attaches BacklightMatching
//     to IOMobileFramebufferLegacy after initial scanout retires, and handles CoreBrightness
//     brightness-nits / brightness updates live.

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" const OSMetaClass *native_baldur_backlight_parent(void);
extern "C" int baldur_gop_is_soft_blank(void) __attribute__((weak_import));
extern "C" void baldur_gop_diag(uint32_t *outRot, uint64_t *outFrames,
                                uint64_t *outTransfers,
                                uint64_t *outRejected) __attribute__((weak_import));
extern "C" void baldur_backlight_run_meta_init(void);

/* Hidden ABI shell matching 26C5035r AppleARMBacklight (size 0x368, 273 vtable slots:
 * 272 IOService slots + handlePCCUpdate). Zero static kext imports. */
class __attribute__((visibility("hidden"))) AppleARMBacklight : public IOService {
protected:
    AppleARMBacklight(const OSMetaClass *meta) : IOService(meta) {
        memset(platformState, 0, sizeof(platformState));
    }
    ~AppleARMBacklight() override = default;
    unsigned char platformState[0x368 - sizeof(IOService)];
public:
    virtual void handlePCCUpdate(int, int) = 0;
};
static_assert(sizeof(AppleARMBacklight) == 0x368, "26C5035r AppleARMBacklight layout");

namespace {

// Nominal panel luminance range for Y700 Gen 5 (TB323FU) 8.8" LCD (AW99706A 12-bit 0..4095).
constexpr uint32_t kMaxNits = 600u;
constexpr uint32_t kMinPct = 5u;
constexpr uint32_t kSliderMax = 65536u;
constexpr uint32_t kMaxRaw = 4095u;

constexpr uint64_t kGccPa = 0x00100000ull;
constexpr uint32_t kGccLen = 0x60000u;
constexpr uint32_t kGccQup2VoteOff = 0x52010u;
constexpr uint32_t kGccQup2VoteBits = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 8);
constexpr uint32_t kGccQup2Cbcrs[5] = {0x23298u, 0x2329cu, 0x232a0u, 0x232b4u, 0x1e4f4u};
constexpr uint32_t kGccQup2S4Rcgr = 0x1e504u;

constexpr uint64_t kSePa = 0x00890000ull;
constexpr uint32_t kSeLen = 0x4000u;
constexpr uint8_t  kAw99706Addr = 0x76u;
constexpr uint8_t  kAw99706Cfg4 = 0x04u; // BRT_MSB [3:0]
constexpr uint8_t  kAw99706Cfg5 = 0x05u; // BRT_LSB [7:0]

// Qualcomm GENI QUPv3 I2C register offsets.
constexpr uint32_t kGeniForceDefault  = 0x0020u;
constexpr uint32_t kGeniOutputCtrl    = 0x0024u;
constexpr uint32_t kGeniCgcCtrl       = 0x0028u;
constexpr uint32_t kGeniStatus        = 0x0040u;
constexpr uint32_t kGeniSerMClkCfg    = 0x0048u;
constexpr uint32_t kGeniIfDisableRo   = 0x0064u;
constexpr uint32_t kGeniFwRevRo       = 0x0068u;
constexpr uint32_t kGeniClkSel        = 0x007cu;
constexpr uint32_t kGeniByteGran      = 0x0254u;
constexpr uint32_t kGeniDmaModeEn     = 0x0258u;
constexpr uint32_t kGeniTxPack0       = 0x0260u;
constexpr uint32_t kGeniTxPack1       = 0x0264u;
constexpr uint32_t kI2cTxTransLen     = 0x026cu;
constexpr uint32_t kI2cRxTransLen     = 0x0270u;
constexpr uint32_t kI2cSclCounters    = 0x0278u;
constexpr uint32_t kGeniRxPack0       = 0x0284u;
constexpr uint32_t kGeniRxPack1       = 0x0288u;
constexpr uint32_t kGeniMCmd0         = 0x0600u;
constexpr uint32_t kGeniMCmdCtrl      = 0x0604u;
constexpr uint32_t kGeniMIrqStatus    = 0x0610u;
constexpr uint32_t kGeniMIrqEn        = 0x0614u;
constexpr uint32_t kGeniMIrqClear     = 0x0618u;
constexpr uint32_t kGeniSIrqEn        = 0x0644u;
constexpr uint32_t kGeniSIrqClear     = 0x0648u;
constexpr uint32_t kGeniTxFifo0       = 0x0700u;
constexpr uint32_t kGeniRxFifo0       = 0x0780u;
constexpr uint32_t kGeniRxFifoStatus  = 0x0804u;
constexpr uint32_t kGeniGsiEventEn    = 0x0e18u;
constexpr uint32_t kGeniIrqEn         = 0x0e1cu;
constexpr uint32_t kGeniDmaGenCfg     = 0x0e30u;

constexpr uint32_t kGeniProtoI2c      = 3u;
constexpr uint32_t kGeniPack8Cfg0     = 0x0004380eu;
constexpr uint32_t kGeniPack8Cfg1     = 0x000c3e0eu;
constexpr uint32_t kI2cCmdWrite       = 1u;
constexpr uint32_t kI2cCmdRead        = 2u;
constexpr uint32_t kI2cStopStretch    = 1u << 2;
constexpr uint32_t kMIrqCmdDone       = 1u << 0;
constexpr uint32_t kMIrqNack          = 1u << 10;
constexpr uint32_t kMIrqBusProto      = 1u << 12;
constexpr uint32_t kMIrqArbLost       = 1u << 13;
constexpr uint32_t kMIrqErrMask       = (1u << 1) | (1u << 2) | (1u << 3) | kMIrqNack | kMIrqBusProto | kMIrqArbLost;

constexpr uint32_t clampPct(int pct) {
    return pct < static_cast<int>(kMinPct) ? kMinPct : (pct > 100 ? 100u : static_cast<uint32_t>(pct));
}
constexpr uint32_t pctFromFixedNits(int32_t fixed) {
    return fixed <= 0 ? kMinPct : clampPct(static_cast<int>(
        (static_cast<uint64_t>(fixed) * 100u + (kMaxNits << 15)) / (kMaxNits << 16)));
}
constexpr uint32_t pctFromSlider(uint32_t value) {
    return value >= kSliderMax ? 100u : clampPct((value * 100u + kSliderMax / 2u) / kSliderMax);
}
constexpr uint32_t rawFromPct(int pct) {
    if (pct <= 0) return 0u;
    const uint32_t p = clampPct(pct);
    return (p * kMaxRaw + 50u) / 100u;
}
constexpr uint32_t sliderFromPct(int pct) {
    return (clampPct(pct) * kSliderMax + 50u) / 100u;
}
constexpr uint32_t milliNitsFromPct(int pct) {
    return clampPct(pct) * kMaxNits * 10u;
}

IOMemoryMap *gGccMap = nullptr;
IOMemoryMap *gSeMap = nullptr;
volatile uint8_t *gSeVa = nullptr;
IOLock *gI2cLock = nullptr;
const OSMetaClass *gBlParent = nullptr;
IOService *volatile gBacklightSvc = nullptr;

volatile uint32_t gHwInited = 0u;
volatile uint32_t gHwReady = 0u;
volatile uint32_t gScheduled = 0u;
volatile int32_t  gCurPct = 55;
volatile uint32_t gCurRaw = 2047u;
volatile uint32_t gBlanked = 0u;
volatile uint32_t gRequests = 0u;
volatile uint32_t gWrites = 0u;
volatile uint32_t gErrors = 0u;
uint32_t gFwRev = 0u;
uint32_t gIfDis = 0u;
uint32_t gBootCfg4 = 0xffu;
uint32_t gBootCfg5 = 0xffu;

__attribute__((noinline))
uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0;
    volatile uint8_t *addr = base + off;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

__attribute__((noinline))
void wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    volatile uint8_t *addr = base + off;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(addr) : "memory");
}

void i2cAbort() {
    wr32(gSeVa, kGeniMCmdCtrl, 1u << 2); // cancel
    for (unsigned i = 0; i < 400u; ++i) {
        if ((rd32(gSeVa, kGeniStatus) & 1u) == 0u) break;
        IODelay(5);
    }
    if (rd32(gSeVa, kGeniStatus) & 1u) {
        wr32(gSeVa, kGeniMCmdCtrl, 1u << 1); // abort
        for (unsigned i = 0; i < 400u; ++i) {
            if ((rd32(gSeVa, kGeniStatus) & 1u) == 0u) break;
            IODelay(5);
        }
    }
    wr32(gSeVa, kGeniMIrqClear, 0xffffffffu);
    wr32(gSeVa, kGeniSIrqClear, 0xffffffffu);
}

bool i2cWaitIdle() {
    for (unsigned i = 0; i < 2000u; ++i) {
        if ((rd32(gSeVa, kGeniStatus) & 1u) == 0u) return true;
        IODelay(2);
    }
    i2cAbort();
    return (rd32(gSeVa, kGeniStatus) & 1u) == 0u;
}

int i2cXferWrite(uint8_t addr, const uint8_t *buf, uint32_t len, bool stretch) {
    if (!gSeVa || !buf || len == 0u || len > 4u) return -22;
    if (!i2cWaitIdle()) return -16;
    wr32(gSeVa, kGeniMIrqClear, 0xffffffffu);
    wr32(gSeVa, kI2cTxTransLen, len);
    uint32_t param = (static_cast<uint32_t>(addr) << 9) | (stretch ? kI2cStopStretch : 0u);
    wr32(gSeVa, kGeniMCmd0, (kI2cCmdWrite << 27) | param);
    uint32_t word = 0u;
    for (uint32_t i = 0; i < len; ++i) {
        word |= static_cast<uint32_t>(buf[i]) << (8u * i);
    }
    wr32(gSeVa, kGeniTxFifo0, word);
    for (unsigned i = 0; i < 4000u; ++i) {
        const uint32_t st = rd32(gSeVa, kGeniMIrqStatus);
        if (st & kMIrqErrMask) {
            wr32(gSeVa, kGeniMIrqClear, st);
            i2cAbort();
            return (st & kMIrqNack) ? -6 : -5;
        }
        if (st & kMIrqCmdDone) {
            wr32(gSeVa, kGeniMIrqClear, st);
            return 0;
        }
        IODelay(5);
    }
    i2cAbort();
    return -110;
}

int i2cRegRead(uint8_t addr, uint8_t reg, uint8_t *outVal) {
    if (!gSeVa || !outVal) return -22;
    // Write 1-byte register offset with repeated-START (STOP_STRETCH).
    int rc = i2cXferWrite(addr, &reg, 1u, true);
    if (rc != 0) return rc;
    wr32(gSeVa, kGeniMIrqClear, 0xffffffffu);
    wr32(gSeVa, kI2cRxTransLen, 1u);
    wr32(gSeVa, kGeniMCmd0, (kI2cCmdRead << 27) | (static_cast<uint32_t>(addr) << 9));
    for (unsigned i = 0; i < 4000u; ++i) {
        const uint32_t st = rd32(gSeVa, kGeniMIrqStatus);
        if (st & kMIrqErrMask) {
            wr32(gSeVa, kGeniMIrqClear, st);
            i2cAbort();
            return (st & kMIrqNack) ? -6 : -5;
        }
        if ((rd32(gSeVa, kGeniRxFifoStatus) & 0x01ffffffu) != 0u) {
            *outVal = static_cast<uint8_t>(rd32(gSeVa, kGeniRxFifo0) & 0xffu);
            for (unsigned j = 0; j < 1000u; ++j) {
                const uint32_t st2 = rd32(gSeVa, kGeniMIrqStatus);
                if (st2 & kMIrqCmdDone) {
                    wr32(gSeVa, kGeniMIrqClear, st2);
                    return 0;
                }
                IODelay(2);
            }
            wr32(gSeVa, kGeniMIrqClear, 0xffffffffu);
            return 0;
        }
        if (st & kMIrqCmdDone) {
            if ((rd32(gSeVa, kGeniRxFifoStatus) & 0x01ffffffu) != 0u) {
                *outVal = static_cast<uint8_t>(rd32(gSeVa, kGeniRxFifo0) & 0xffu);
                wr32(gSeVa, kGeniMIrqClear, st);
                return 0;
            }
            wr32(gSeVa, kGeniMIrqClear, st);
            return -5;
        }
        IODelay(5);
    }
    i2cAbort();
    return -110;
}

int i2cRegWrite(uint8_t addr, uint8_t reg, uint8_t val) {
    const uint8_t pkt[2] = {reg, val};
    return i2cXferWrite(addr, pkt, 2u, false);
}

int hwWriteRaw(uint32_t raw) {
    if (!__atomic_load_n(&gHwReady, __ATOMIC_ACQUIRE) || !gI2cLock) {
        return -19;
    }
    if (raw > kMaxRaw) raw = kMaxRaw;
    IOLockLock(gI2cLock);
    const int r1 = i2cRegWrite(kAw99706Addr, kAw99706Cfg4, static_cast<uint8_t>((raw >> 8) & 0x0fu));
    const int r2 = (r1 == 0) ? i2cRegWrite(kAw99706Addr, kAw99706Cfg5, static_cast<uint8_t>(raw & 0xffu)) : r1;
    IOLockUnlock(gI2cLock);
    if (r2 == 0) {
        __atomic_store_n(&gCurRaw, raw, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gWrites, 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_add_fetch(&gErrors, 1u, __ATOMIC_RELAXED);
    }
    return r2;
}

bool blobProp(IOService *service, const char *name, const void *bytes, unsigned length) {
    OSData *data = OSData::withBytes(bytes, length);
    const bool ok = data && service->setProperty(name, data);
    OSSafeReleaseNULL(data);
    return ok;
}
bool numObj(OSDictionary *dict, const char *name, uint32_t val) {
    OSNumber *n = OSNumber::withNumber(val, 32);
    const bool ok = n && dict->setObject(name, n);
    OSSafeReleaseNULL(n);
    return ok;
}
bool rangeObj(OSDictionary *params, const char *name, uint32_t min, uint32_t max, uint32_t value) {
    OSDictionary *entry = OSDictionary::withCapacity(3);
    const bool ok = entry && numObj(entry, "min", min) && numObj(entry, "max", max) &&
                    numObj(entry, "value", value) && params->setObject(name, entry);
    OSSafeReleaseNULL(entry);
    return ok;
}
bool publishParams(IOService *service, int pct) {
    OSDictionary *p = OSDictionary::withCapacity(3);
    const bool ok = p &&
        rangeObj(p, "brightness", 0u, kSliderMax, sliderFromPct(pct)) &&
        rangeObj(p, "rawBrightness", 0u, kMaxRaw, rawFromPct(pct)) &&
        rangeObj(p, "BrightnessMilliNits", milliNitsFromPct(kMinPct), milliNitsFromPct(100), milliNitsFromPct(pct)) &&
        service->setProperty("IODisplayParameters", p);
    OSSafeReleaseNULL(p);
    return ok;
}

}  // namespace

class BaldurBacklight final : public AppleARMBacklight {
    OSDeclareDefaultStructors(BaldurBacklight)
public:
    void handlePCCUpdate(int, int) override {}
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        static constexpr uint32_t table[] = {
            0, 30u << 16, 36u << 16, 44u << 16, 54u << 16, 66u << 16, 80u << 16, 98u << 16, 120u << 16,
            147u << 16, 179u << 16, 219u << 16, 268u << 16, 328u << 16, 401u << 16, 491u << 16, kMaxNits << 16
        };
        const uint8_t force = 1u;
        const uint32_t peak = kMaxNits << 16;
        OSDictionary *cal = OSDictionary::withCapacity(6);
        const bool ready = cal &&
            numObj(cal, "lMinProduct", table[1]) && numObj(cal, "lMinPanel", table[1]) &&
            numObj(cal, "lMidProduct", table[8]) && numObj(cal, "lMidPanel", table[8]) &&
            numObj(cal, "lMaxProduct", peak) && numObj(cal, "lMaxPanel", peak) &&
            setProperty("backlight-calibration-parameters", cal) &&
            blobProp(this, "backlight-marketing-table", table, sizeof(table)) &&
            blobProp(this, "LmaxProduct", &peak, sizeof(peak)) &&
            setProperty("LminProduct", 30ULL, 32) &&
            setProperty("LmidProduct", 120ULL, 32) &&
            blobProp(this, "force-brightness-control", &force, sizeof(force)) &&
            setProperty("Built-In", kOSBooleanTrue) &&
            publishParams(this, __atomic_load_n(&gCurPct, __ATOMIC_ACQUIRE)) &&
            setProperty("backlight-control", kOSBooleanTrue);
        OSSafeReleaseNULL(cal);
        if (!ready) IOService::stop(provider);
        return ready;
    }

    IOReturn setProperties(OSObject *obj) override {
        OSDictionary *d = OSDynamicCast(OSDictionary, obj);
        if (!d) return kIOReturnBadArgument;
        OSNumber *nits = OSDynamicCast(OSNumber, d->getObject("brightness-nits"));
        OSNumber *level = OSDynamicCast(OSNumber, d->getObject("brightness"));
        if (!nits && !level) {
            return kIOReturnSuccess;
        }
        if ((&baldur_gop_is_soft_blank != nullptr && baldur_gop_is_soft_blank()) ||
            __atomic_load_n(&gBlanked, __ATOMIC_ACQUIRE)) {
            return kIOReturnSuccess;
        }
        const uint32_t raw = (nits ? nits : level)->unsigned32BitValue();
        const uint32_t pct = nits ? pctFromFixedNits(static_cast<int32_t>(raw)) : pctFromSlider(raw);
        const uint32_t cnt = __atomic_add_fetch(&gRequests, 1u, __ATOMIC_RELAXED);
        if (cnt <= 4u || (cnt % 32u) == 0u) {
            printf("BALDUR Backlight: native req#%u nits=%u pct=%u\n", cnt, nits ? 1u : 0u, pct);
        }
        __atomic_store_n(&gCurPct, static_cast<int32_t>(pct), __ATOMIC_RELEASE);
        (void)hwWriteRaw(rawFromPct(static_cast<int>(pct)));
        (void)publishParams(this, static_cast<int>(pct));
        return kIOReturnSuccess;
    }
};

/* Manual runtime metaclass binding matching NativeAES.cpp / NativeSoftGpu.cpp. */
BaldurBacklight::MetaClass BaldurBacklight::gMetaClass;
const OSMetaClass *const BaldurBacklight::metaClass = &BaldurBacklight::gMetaClass;
const OSMetaClass *const BaldurBacklight::superClass = &IOService::gMetaClass;
BaldurBacklight::BaldurBacklight(const OSMetaClass *meta) : AppleARMBacklight(meta) {}
BaldurBacklight::~BaldurBacklight() {}
const OSMetaClass *BaldurBacklight::getMetaClass() const { return &gMetaClass; }
BaldurBacklight::MetaClass::MetaClass()
    : OSMetaClass("BaldurBacklight", native_baldur_backlight_parent(), sizeof(BaldurBacklight)) {}
OSDefineBasicStructors(BaldurBacklight, AppleARMBacklight)
OSDefineOperatorMethods(BaldurBacklight)

extern "C" const OSMetaClass *native_baldur_backlight_parent(void)
{
    if (!gBlParent) {
        panic("BALDUR Backlight: AppleARMBacklight parent not resolved before metaclass init");
    }
    return gBlParent;
}

extern "C" void baldur_backlight_hw_init(void)
{
    uint32_t enabled = 1u;
    (void)PE_parse_boot_argn("baldur-bl", &enabled, sizeof(enabled));
    if (!enabled) {
        printf("BALDUR Backlight: disabled via baldur-bl=0\n");
        return;
    }
    if (__atomic_exchange_n(&gHwInited, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    gI2cLock = IOLockAlloc();
    if (!gI2cLock) {
        return;
    }

    // 1. Enable QUP2 wrapper + SE4 (i2c12) clocks via SM8850P GCC vote 0x52010.
    IODeviceMemory *gccMem = IODeviceMemory::withRange(kGccPa, kGccLen);
    if (!gccMem) {
        printf("BALDUR Backlight: GCC range failed\n");
        return;
    }
    gGccMap = gccMem->map(kIOMapInhibitCache);
    gccMem->release();
    if (!gGccMap || !gGccMap->getVirtualAddress()) {
        printf("BALDUR Backlight: GCC map failed\n");
        return;
    }
    volatile uint8_t *gcc = reinterpret_cast<volatile uint8_t *>(gGccMap->getVirtualAddress());

    // Ensure QUP2 SE4 RCG is running (default XO 19.2 MHz if root is off).
    const uint32_t rcgrCmd = rd32(gcc, kGccQup2S4Rcgr);
    if (rcgrCmd & (1u << 31)) {
        wr32(gcc, kGccQup2S4Rcgr + 4u, 0u); // XO 19.2 MHz, div=1
        wr32(gcc, kGccQup2S4Rcgr, rcgrCmd | 1u);
        for (unsigned i = 0; i < 200u; ++i) {
            if ((rd32(gcc, kGccQup2S4Rcgr) & 1u) == 0u) break;
            IODelay(5);
        }
    }
    wr32(gcc, kGccQup2VoteOff, rd32(gcc, kGccQup2VoteOff) | kGccQup2VoteBits);
    for (unsigned c = 0; c < 5u; ++c) {
        for (unsigned t = 0; t < 200u; ++t) {
            if ((rd32(gcc, kGccQup2Cbcrs[c]) & 0x80000000u) == 0u) break;
            IODelay(5);
        }
    }

    // 2. Map QUP2 SE4 (i2c12 @ 0x00890000) and verify GENI I2C FIFO availability.
    IODeviceMemory *seMem = IODeviceMemory::withRange(kSePa, kSeLen);
    if (!seMem) {
        printf("BALDUR Backlight: SE4 range failed\n");
        return;
    }
    gSeMap = seMem->map(kIOMapInhibitCache);
    seMem->release();
    if (!gSeMap || !gSeMap->getVirtualAddress()) {
        printf("BALDUR Backlight: SE4 map failed\n");
        return;
    }
    gSeVa = reinterpret_cast<volatile uint8_t *>(gSeMap->getVirtualAddress());
    gFwRev = rd32(gSeVa, kGeniFwRevRo);
    gIfDis = rd32(gSeVa, kGeniIfDisableRo);
    const uint32_t proto = (gFwRev >> 8) & 0xffu;
    if (proto != kGeniProtoI2c || (gIfDis & 1u) != 0u) {
        printf("BALDUR Backlight: QUP2 SE4 unsupported fw=%08x proto=%u if_dis=%08x\n",
               gFwRev, proto, gIfDis);
        return;
    }

    if (!i2cWaitIdle()) {
        printf("BALDUR Backlight: QUP2 SE4 busy\n");
        return;
    }
    wr32(gSeVa, kGeniGsiEventEn, 0u);
    wr32(gSeVa, kGeniIrqEn, 0u);
    wr32(gSeVa, kGeniMIrqClear, 0xffffffffu);
    wr32(gSeVa, kGeniSIrqClear, 0xffffffffu);
    wr32(gSeVa, kGeniCgcCtrl, rd32(gSeVa, kGeniCgcCtrl) | 0x7fu);
    wr32(gSeVa, kGeniDmaGenCfg, rd32(gSeVa, kGeniDmaGenCfg) | 0xfu);
    wr32(gSeVa, kGeniOutputCtrl, 0x7fu);
    wr32(gSeVa, kGeniForceDefault, 1u);
    wr32(gSeVa, kGeniDmaModeEn, 0u);
    wr32(gSeVa, kGeniSIrqEn, 0u);
    wr32(gSeVa, kGeniMIrqEn, kMIrqCmdDone | kMIrqErrMask);
    wr32(gSeVa, kGeniTxPack0, kGeniPack8Cfg0);
    wr32(gSeVa, kGeniTxPack1, kGeniPack8Cfg1);
    wr32(gSeVa, kGeniRxPack0, kGeniPack8Cfg0);
    wr32(gSeVa, kGeniRxPack1, kGeniPack8Cfg1);
    wr32(gSeVa, kGeniByteGran, 0u);

    // Preserve UEFI's I2C timing if already programmed; otherwise configure 400 kHz from 19.2 MHz.
    if ((rd32(gSeVa, kGeniSerMClkCfg) & 1u) == 0u || rd32(gSeVa, kI2cSclCounters) == 0u) {
        wr32(gSeVa, kGeniClkSel, 0u);
        wr32(gSeVa, kGeniSerMClkCfg, (1u << 4) | 1u); // div=1, enable
        wr32(gSeVa, kI2cSclCounters, (10u << 20) | (24u << 10) | 48u);
    }

    // 3. Read-only probe of AW99706A CFG4/CFG5 before allowing any writes.
    uint8_t c4 = 0xffu, c5 = 0xffu;
    const int r4 = i2cRegRead(kAw99706Addr, kAw99706Cfg4, &c4);
    const int r5 = (r4 == 0) ? i2cRegRead(kAw99706Addr, kAw99706Cfg5, &c5) : r4;
    gBootCfg4 = c4;
    gBootCfg5 = c5;
    if (r5 != 0) {
        printf("BALDUR Backlight: AW99706A@0x76 probe failed r4=%d r5=%d fw=%08x\n", r4, r5, gFwRev);
        return;
    }
    const uint32_t raw = ((static_cast<uint32_t>(c4) & 0x0fu) << 8) | c5;
    const int pct = static_cast<int>(clampPct(static_cast<int>((raw * 100u + kMaxRaw / 2u) / kMaxRaw)));
    __atomic_store_n(&gCurRaw, raw, __ATOMIC_RELEASE);
    __atomic_store_n(&gCurPct, pct, __ATOMIC_RELEASE);
    __atomic_store_n(&gHwReady, 1u, __ATOMIC_RELEASE);
    printf("BALDUR Backlight: AW99706A@0x76 online (fw=%08x cfg4=%02x cfg5=%02x raw=%u pct=%d%%)\n",
           gFwRev, c4, c5, raw, pct);
}

extern "C" int baldur_backlight_get_pct(void)
{
    return static_cast<int>(__atomic_load_n(&gCurPct, __ATOMIC_ACQUIRE));
}

extern "C" int baldur_backlight_set_pct(int pct)
{
    if (pct <= 0) {
        return hwWriteRaw(0u);
    }
    const int clamped = static_cast<int>(clampPct(pct));
    __atomic_store_n(&gCurPct, clamped, __ATOMIC_RELEASE);
    const int rc = hwWriteRaw(rawFromPct(clamped));
    IOService *svc = __atomic_load_n(&gBacklightSvc, __ATOMIC_ACQUIRE);
    if (svc) {
        (void)publishParams(svc, clamped);
    }
    return rc;
}

extern "C" void baldur_backlight_set_blank(int blank)
{
    const uint32_t b = blank ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&gBlanked, b, __ATOMIC_ACQ_REL);
    if (prev == b || !__atomic_load_n(&gHwReady, __ATOMIC_ACQUIRE)) {
        return;
    }
    if (b) {
        (void)hwWriteRaw(0u);
    } else {
        const int pct = __atomic_load_n(&gCurPct, __ATOMIC_ACQUIRE);
        (void)hwWriteRaw(rawFromPct(pct));
    }
}

extern "C" void baldur_backlight_diag(void)
{
    printf("BALDUR Backlight: hw=%u svc=%u pct=%d raw=%u blank=%u fw=%08x boot=%02x%02x req=%u wr=%u err=%u\n",
           __atomic_load_n(&gHwReady, __ATOMIC_ACQUIRE),
           __atomic_load_n(&gBacklightSvc, __ATOMIC_ACQUIRE) ? 1u : 0u,
           __atomic_load_n(&gCurPct, __ATOMIC_ACQUIRE),
           __atomic_load_n(&gCurRaw, __ATOMIC_ACQUIRE),
           __atomic_load_n(&gBlanked, __ATOMIC_ACQUIRE),
           gFwRev, gBootCfg4, gBootCfg5,
           __atomic_load_n(&gRequests, __ATOMIC_RELAXED),
           __atomic_load_n(&gWrites, __ATOMIC_RELAXED),
           __atomic_load_n(&gErrors, __ATOMIC_RELAXED));
}

namespace {
void registerAppleBacklight(IOService *fb) {
    const OSSymbol *sym = OSSymbol::withCString("AppleARMBacklight");
    const OSMetaClass *meta = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    OSSafeReleaseNULL(sym);
    if (!meta || meta->getClassSize() != sizeof(AppleARMBacklight)) {
        printf("BALDUR Backlight: AppleARMBacklight meta=%p size=%#x (want %#zx)\n",
               (const void *)meta, meta ? meta->getClassSize() : 0u, sizeof(AppleARMBacklight));
        return;
    }
    gBlParent = meta;
    void *load = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!load) return;
    baldur_backlight_run_meta_init();
    if (OSMetaClass::postModLoad(load) != kOSReturnSuccess) {
        printf("BALDUR Backlight: postModLoad failed\n");
        return;
    }
    IOService *parent = IOService::getResourceService();
    BaldurBacklight *bl = OSTypeAlloc(BaldurBacklight);
    OSDictionary *match = OSDictionary::withCapacity(1);
    OSDictionary *props = OSDictionary::withCapacity(1);
    bool attached = false;
    if (parent && bl && props && match &&
        props->setObject("backlight-control", kOSBooleanTrue) &&
        match->setObject("IOPropertyMatch", props) &&
        bl->init() &&
        (attached = bl->attach(parent)) &&
        bl->start(parent)) {
        bl->setName("BALDUR AW99706A Backlight");
        fb->setProperty("BacklightMatching", match);
        __atomic_store_n(&gBacklightSvc, static_cast<IOService *>(bl), __ATOMIC_RELEASE);
        bl->registerService();
        printf("BALDUR Backlight: AppleARMBacklight service registered (Control Center ready)\n");
    } else {
        if (attached && bl) bl->detach(parent);
        OSSafeReleaseNULL(bl);
        printf("BALDUR Backlight: AppleARMBacklight registration failed\n");
    }
    OSSafeReleaseNULL(props);
    OSSafeReleaseNULL(match);
}

void backlightAttachWorker(void *arg, wait_result_t) {
    IOService *fb = static_cast<IOService *>(arg);
    // Defer until WindowServer has presented initial frames so CoreDisplay startup is unaffected.
    uint64_t xfers = 0;
    for (unsigned i = 0; i < 240u; ++i) {
        if (&baldur_gop_diag != nullptr) {
            baldur_gop_diag(nullptr, nullptr, &xfers, nullptr);
        }
        if (xfers > 0u) break;
        IOSleep(500);
    }
    if (xfers > 0u && !fb->isInactive()) {
        IOSleep(15000);
        if (!fb->isInactive()) {
            baldur_backlight_hw_init();
            registerAppleBacklight(fb);
        }
    }
    fb->release();
    thread_terminate(current_thread());
}
}  // namespace

extern "C" void baldur_backlight_attach(IOService *fb)
{
    uint32_t enabled = 1u;
    (void)PE_parse_boot_argn("baldur-bl", &enabled, sizeof(enabled));
    if (!enabled || !fb) return;
    if (__atomic_exchange_n(&gScheduled, 1u, __ATOMIC_ACQ_REL)) return;
    fb->retain();
    thread_t thread = nullptr;
    if (kernel_thread_start(backlightAttachWorker, fb, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        fb->release();
    }
}
