// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR (TB323FU / SM8850P) DWC3 xHCI USB Host driver:
//  - Registers the 3 macOS 27.3 USB HID IOCatalogue personalities
//    (IOUSBHostHIDDevice class 3 subclass 0/1 + IOHIDEventDriver Transport=USB).
//  - Quiesces BaldurUsbCdc and switches APPS SMMU SID 0x40 to Stage-1 bypass
//    (CBA2R=1, CBAR=0x1f300, SCTLR=0) for full 1:1 physical DMA pass-through.
//  - Switches DWC3 (0x0a600000) + QSCRATCH (0x0a6f8800) cleanly to Host mode,
//    halts and HCRST-resets xHCI, and attaches runtime-adopted BaldurXhciHost
//    onto deferred BaldurUsbHostNub ("usb-host0").
//  - Controls TB323FU dual USB-C HS port mux on TLMM GPIO 30 (0x0f100000 + 30*0x1000):
//      0 = short-edge bottom (USB 3.2 + HS)
//      1 = long-edge side (USB 2.0)
//      2 = auto-scan (default: start at 0, toggle every 4s when all ports CCS==0,
//          latch onto connected port and only resume toggling if disconnected > 8s).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <machine/machine_routines.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void baldur_usbhost_meta_init(void) __asm__("__GLOBAL__sub_I_BaldurUsbHost.cpp");
extern "C" bool baldur_xhcihost_register(void);
extern "C" void baldur_usb_cdc_quiesce(void) __attribute__((weak_import));
extern "C" int baldur_usb_cdc_smmu_bypass(void) __attribute__((weak_import));
extern "C" int baldur_usb_cdc_ready(void) __attribute__((weak_import));
extern "C" int baldur_usb_cdc_pc_connected(void) __attribute__((weak_import));
extern "C" int baldur_usb_cdc_host_requested(void) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                      uint32_t *readback, uint64_t *router) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));

namespace {

constexpr uint64_t kDwc3Phys = 0x0a600000ull;
constexpr uint32_t kDwc3MapBytes = 0x10000u;
constexpr uint32_t kXhciWindowBytes = 0x8000u;
constexpr uint32_t kDwc3GicIntid = 165u; /* SM8850P usb_dwc3: GIC_SPI 133 (32 + 133), level-high */

constexpr uint64_t kQscratchPhys = 0x0a6f8800ull;
constexpr uint64_t kTlmmBasePhys = 0x0f100000ull;
constexpr uint32_t kUsbMuxGpio = 30u;

/* SM8850P (kaanapali) SPMI PMIC Arbiter v8 & pmih0108 eUSB2 repeater (bus 1, SID 7, 0xfd00) */
constexpr uint64_t kSpmiCorePhys = 0x0c400000ull;
constexpr uint32_t kSpmiCoreBytes = 0x3000u;
constexpr uint64_t kSpmiMapPhys = 0x0c403000ull;
constexpr uint32_t kSpmiMapBytes = 0x8000u;
constexpr uint64_t kSpmiBus1OwnPhys = 0x0c43b000ull;
constexpr uint32_t kSpmiBus1OwnBytes = 0x4000u;
constexpr uint64_t kSpmiObsPhys = 0x0c4c0000ull;
constexpr uint32_t kSpmiObsBytes = 0x400000u;
constexpr uint64_t kSpmiRwPhys = 0x0c900000ull;
constexpr uint32_t kSpmiRwBytes = 0x400000u;
constexpr uint16_t kRepeaterPpid = 0x07fdu;
constexpr uint8_t kRepStatus = 0x08u;
constexpr uint8_t kRepEnable = 0x46u;
constexpr uint8_t kRepForceEn5 = 0xe8u;
constexpr uint8_t kRepForceVal5 = 0xedu;
constexpr uint8_t kRepEnableBit = 0x80u;
constexpr uint8_t kRepForce19p2 = 0x40u;

constexpr uint64_t kAppsSmmuPhys = 0x15000000ull;
constexpr uint32_t kAppsSmmuBytes = 0x200000u;
constexpr uint32_t kUsbSmmuSid = 0x40u;
/* TB323FU RAM windows mapped 1:1 in APPS SMMU Stage-1 WB-IS:
 *  - Low DDR <4 GiB: [0x80000000, 0xc0000000) via L1[2] (1 GiB block)
 *                    [0xc0000000, 0xfc000000) via L1[3] -> L2[0..479] (2 MiB blocks,
 *                    stopping before the 0xfc800000 GOP framebuffer)
 *  - High DDR:       [0x8c0000000, 0xc00000000) via L1[35..47] (13 GiB, 1 GiB blocks) */
constexpr uint32_t kLowDramL1Idx = 2u;
constexpr uint32_t kLow3gL1Idx = 3u;
constexpr uint32_t kLow3gL2Blocks = 480u; /* 480 * 2 MiB = 960 MiB: [0xc0000000, 0xfc000000) */
constexpr uint32_t kDramL1Start = 35u;
constexpr uint32_t kDramL1End = 48u;
constexpr uint32_t kSmmuPtBytes = 8192u;  /* page 0 = L1, page 1 = L2 for L1[3] */
constexpr uint64_t kSmmuL1BlockWbIs = 0x0060000000000741ull; /* UXN|PXN|AF|SH_INNER|AP_RW|Attr0|Block */
constexpr uint64_t kSmmuL1TableDesc = 0x3ull;
constexpr uint32_t kSmmuQcomDummyVal = 0xffffffffu;

/* DWC3 global & device register offsets */
constexpr uint32_t kDwcGctl = 0xc110u;
constexpr uint32_t kDwcGsts = 0xc118u;
constexpr uint32_t kDwcGuctl1 = 0xc11cu;
constexpr uint32_t kDwcGsnpsid = 0xc120u;
constexpr uint32_t kDwcGuctl = 0xc12cu;
constexpr uint32_t kDwcGusb2PhyCfg = 0xc200u;
constexpr uint32_t kDwcGusb3PipeCtl = 0xc2c0u;
constexpr uint32_t kDwcGevntSiz0 = 0xc408u;
constexpr uint32_t kDwcDctl = 0xc704u;
constexpr uint32_t kDwcDsts = 0xc70cu;

/* xHCI operational registers (from CAPLENGTH) */
constexpr uint32_t kXhciOpUsbCmd = 0x00u;
constexpr uint32_t kXhciOpUsbSts = 0x04u;
constexpr uint32_t kXhciOpPortBase = 0x400u;
constexpr uint32_t kXhciOpPortStride = 0x10u;

/* APPS SMMU (qsmmu-v500) registers */
constexpr uint32_t kSmmuSmrBase = 0x800u;
constexpr uint32_t kSmmuS2crBase = 0xc00u;
constexpr uint32_t kSmmuCbarBypass = 0x1f300u;
constexpr uint32_t kSmmuFsrFaultMask = 0xc00001feu;

uint32_t gUsbHostStarted = 0;
uint32_t gUsbHostMode = 1u;
bool gHidPersonalitiesAdded = false;

IOMemoryMap *gDwcMap = nullptr;
IOMemoryMap *gQsMap = nullptr;
IOMemoryMap *gTlmmMap = nullptr;
IOMemoryMap *gSmmuCbMap = nullptr;
IOBufferMemoryDescriptor *gSmmuL1Desc = nullptr;
uintptr_t gDwcVa = 0;
uintptr_t gQsVa = 0;
uintptr_t gTlmmVa = 0;
uintptr_t gSmmuCbVa = 0;

uint32_t gPortMode = 2u;   /* 0 = short-edge, 1 = long-edge, 2 = auto */
uint32_t gActivePort = 0u;
const char *volatile gUsbHostStep = "uninit";
volatile uint32_t gUsbHostErr = 0u;
volatile uint32_t gUsbHostPorts = 0u;
volatile uint32_t gUsbHostPortsc0 = 0u;

struct PolledIrqState {
    IOInterruptAction action;
    OSObject *target;
    void *refCon;
    IOService *nub;
    volatile uint32_t enabled;
    volatile uint32_t inFlight;
    volatile uint32_t closed;
    volatile uint32_t pollThreadStarted;
    volatile uint32_t hwAttached;
    volatile uint32_t hwTried;
    volatile uint32_t polled;
    volatile uint32_t stormCount;
    volatile uint64_t stormWindowStart;
    volatile uint64_t stormWindowTicks;
    volatile uint64_t delivered;
    volatile uint64_t hwEntries;
};
PolledIrqState gIrq = {nullptr, nullptr, nullptr, nullptr, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0};
uint32_t gIrqWaitToken = 0;

inline uint32_t rd32(uintptr_t addr)
{
    uint32_t val = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

inline void wr32(uintptr_t addr, uint32_t val)
{
    __asm__ volatile("str %w0, [%1]" : : "r"(val), "r"(addr) : "memory");
}

inline void dsbSy(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

uint64_t nowMs(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

bool mapMmioRange(uint64_t physAddr, uint32_t bytes, IOMemoryMap **outMap, uintptr_t *outVa)
{
    const uint64_t pageBase = physAddr & ~0xfffull;
    const uint32_t offset = (uint32_t)(physAddr - pageBase);
    const uint32_t mapLen = (offset + bytes + 0xfffu) & ~0xfffu;
    IODeviceMemory *mem = IODeviceMemory::withRange(pageBase, mapLen);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!map) {
        return false;
    }
    *outMap = map;
    *outVa = (uintptr_t)map->getVirtualAddress() + offset;
    return true;
}

void xhciPrimaryIrq(void *)
{
    __atomic_add_fetch(&gIrq.hwEntries, 1u, __ATOMIC_RELAXED);
    const uint64_t now = mach_absolute_time();
    if (gIrq.stormWindowTicks != 0) {
        const uint64_t winStart = __atomic_load_n(&gIrq.stormWindowStart, __ATOMIC_RELAXED);
        if (now - winStart > gIrq.stormWindowTicks) {
            __atomic_store_n(&gIrq.stormWindowStart, now, __ATOMIC_RELAXED);
            __atomic_store_n(&gIrq.stormCount, 1u, __ATOMIC_RELAXED);
        } else if (__atomic_add_fetch(&gIrq.stormCount, 1u, __ATOMIC_RELAXED) >= 20000u) {
            if (armcpu_spi_mask) {
                (void)armcpu_spi_mask(kDwc3GicIntid, true);
            }
            if (!__atomic_exchange_n(&gIrq.polled, 1u, __ATOMIC_ACQ_REL)) {
                thread_wakeup((event_t)&gIrqWaitToken);
            }
            return;
        }
    }
    if (__atomic_load_n(&gIrq.closed, __ATOMIC_SEQ_CST) ||
        !__atomic_load_n(&gIrq.enabled, __ATOMIC_SEQ_CST)) {
        if (armcpu_spi_mask) {
            (void)armcpu_spi_mask(kDwc3GicIntid, true);
        }
        return;
    }
    IOInterruptAction liveAct = __atomic_load_n(&gIrq.action, __ATOMIC_ACQUIRE);
    if (!liveAct) {
        if (armcpu_spi_mask) {
            (void)armcpu_spi_mask(kDwc3GicIntid, true);
        }
        return;
    }
    __atomic_add_fetch(&gIrq.inFlight, 1u, __ATOMIC_SEQ_CST);
    liveAct(gIrq.target, gIrq.refCon, gIrq.nub, 0);
    __atomic_add_fetch(&gIrq.delivered, 1u, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&gIrq.inFlight, 1u, __ATOMIC_SEQ_CST);
}

void pollIrqWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "baldur-usbhost-irq");
    for (;;) {
        const uint32_t polled = __atomic_load_n(&gIrq.polled, __ATOMIC_ACQUIRE);
        const uint32_t closed = __atomic_load_n(&gIrq.closed, __ATOMIC_SEQ_CST);
        const uint32_t enabled = __atomic_load_n(&gIrq.enabled, __ATOMIC_SEQ_CST);
        const IOInterruptAction act = __atomic_load_n(&gIrq.action, __ATOMIC_ACQUIRE);
        if (!polled || closed || !enabled || !act) {
            assert_wait_timeout((event_t)&gIrqWaitToken, THREAD_UNINT, 250u, NSEC_PER_MSEC);
            thread_block(THREAD_CONTINUE_NULL);
            continue;
        }
        IOSleep(1u);
        const boolean_t wasInt = ml_set_interrupts_enabled(FALSE);
        __atomic_add_fetch(&gIrq.inFlight, 1u, __ATOMIC_SEQ_CST);
        IOInterruptAction liveAct = nullptr;
        OSObject *tgt = nullptr;
        void *rc = nullptr;
        IOService *n = nullptr;
        if (!__atomic_load_n(&gIrq.closed, __ATOMIC_SEQ_CST) &&
            __atomic_load_n(&gIrq.enabled, __ATOMIC_SEQ_CST)) {
            liveAct = __atomic_load_n(&gIrq.action, __ATOMIC_ACQUIRE);
            tgt = gIrq.target;
            rc = gIrq.refCon;
            n = gIrq.nub;
        }
        if (liveAct) {
            liveAct(tgt, rc, n, 0);
            __atomic_add_fetch(&gIrq.delivered, 1u, __ATOMIC_RELAXED);
        }
        __atomic_sub_fetch(&gIrq.inFlight, 1u, __ATOMIC_SEQ_CST);
        ml_set_interrupts_enabled(wasInt);
    }
}

void ensurePollThreadStarted(void)
{
    if (__atomic_exchange_n(&gIrq.pollThreadStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t t = nullptr;
    if (kernel_thread_start(pollIrqWorker, nullptr, &t) == KERN_SUCCESS) {
        thread_deallocate(t);
    } else {
        __atomic_store_n(&gIrq.pollThreadStarted, 0u, __ATOMIC_RELEASE);
        printf("BALDUR UsbHost: failed to start polled IRQ thread\n");
    }
}

bool setDictStr(OSDictionary *d, const char *k, const char *v)
{
    OSString *s = OSString::withCString(v);
    if (!s) {
        return false;
    }
    const bool ok = d->setObject(k, s);
    s->release();
    return ok;
}

bool setDictU32(OSDictionary *d, const char *k, uint32_t v)
{
    OSNumber *n = OSNumber::withNumber(v, 32);
    if (!n) {
        return false;
    }
    const bool ok = d->setObject(k, n);
    n->release();
    return ok;
}

OSDictionary *makeUsbHidIfaceMatch(uint32_t subClass)
{
    OSDictionary *d = OSDictionary::withCapacity(8);
    if (!d) {
        return nullptr;
    }
    if (!setDictStr(d, "CFBundleIdentifier", "com.apple.driver.usb.IOUSBHostHIDDevice") ||
        !setDictStr(d, "IOClass", "IOUSBHostHIDDevice") ||
        !setDictStr(d, "IOProviderClass", "IOUSBHostInterface") ||
        !setDictU32(d, "bInterfaceClass", 3u) ||
        !setDictU32(d, "bInterfaceSubClass", subClass) ||
        !setDictU32(d, "IOProbeScore", 2000u) ||
        !setDictStr(d, "HIDDefaultBehavior", "")) {
        d->release();
        return nullptr;
    }
    return d;
}

OSDictionary *makeUsbHidEventDriverMatch(void)
{
    static const uint32_t kPairs[5][2] = {
        {1u, 1u},   /* Generic Desktop: Pointer */
        {1u, 2u},   /* Generic Desktop: Mouse */
        {1u, 6u},   /* Generic Desktop: Keyboard */
        {1u, 7u},   /* Generic Desktop: Keypad */
        {12u, 1u},  /* Consumer: Consumer Control */
    };
    OSDictionary *d = OSDictionary::withCapacity(8);
    OSDictionary *propMatch = OSDictionary::withCapacity(2);
    OSArray *pairs = OSArray::withCapacity(5);
    if (!d || !propMatch || !pairs) {
        OSSafeReleaseNULL(d);
        OSSafeReleaseNULL(propMatch);
        OSSafeReleaseNULL(pairs);
        return nullptr;
    }
    bool ok = setDictStr(propMatch, "Transport", "USB");
    for (unsigned i = 0; ok && i < 5u; ++i) {
        OSDictionary *p = OSDictionary::withCapacity(2);
        ok = p && setDictU32(p, "DeviceUsagePage", kPairs[i][0]) &&
             setDictU32(p, "DeviceUsage", kPairs[i][1]) && pairs->setObject(p);
        OSSafeReleaseNULL(p);
    }
    ok = ok &&
         setDictStr(d, "CFBundleIdentifier", "com.apple.iokit.IOHIDFamily") &&
         setDictStr(d, "IOClass", "IOHIDEventDriver") &&
         setDictStr(d, "IOProviderClass", "IOHIDInterface") &&
         d->setObject("IOPropertyMatch", propMatch) &&
         d->setObject("DeviceUsagePairs", pairs) &&
         setDictU32(d, "IOProbeScore", 2000u);
    propMatch->release();
    pairs->release();
    if (!ok) {
        d->release();
        return nullptr;
    }
    return d;
}

void registerUsbHidPersonalities(void)
{
    if (gHidPersonalitiesAdded || !gIOCatalogue) {
        return;
    }
    OSArray *arr = OSArray::withCapacity(3);
    OSDictionary *m0 = makeUsbHidIfaceMatch(0u);
    OSDictionary *m1 = makeUsbHidIfaceMatch(1u);
    OSDictionary *m2 = makeUsbHidEventDriverMatch();
    if (arr && m0 && m1 && m2) {
        arr->setObject(m0);
        arr->setObject(m1);
        arr->setObject(m2);
        const bool added = gIOCatalogue->addDrivers(arr, true);
        gHidPersonalitiesAdded = added;
        printf("BALDUR UsbHost: registered 3 USB HID IOCatalogue personalities -> %s\n",
               added ? "OK" : "FAILED");
    } else {
        printf("BALDUR UsbHost: failed to build USB HID personality dicts\n");
    }
    OSSafeReleaseNULL(m0);
    OSSafeReleaseNULL(m1);
    OSSafeReleaseNULL(m2);
    OSSafeReleaseNULL(arr);
}

void cleanDcacheRange(const void *va, size_t bytes)
{
    uintptr_t p = (uintptr_t)va & ~(uintptr_t)63u;
    const uintptr_t end = ((uintptr_t)va + bytes + 63u) & ~(uintptr_t)63u;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    dsbSy();
}

bool spmiV8Read(uintptr_t obsVa, uint16_t apid, uint8_t reg, uint8_t *out)
{
    const uint32_t off = 0x20u * (uint32_t)apid;
    if (off + 0x20u > kSpmiObsBytes) {
        return false;
    }
    wr32(obsVa + off + 0x00u, (1u << 27) | ((uint32_t)reg << 4));
    dsbSy();
    for (unsigned i = 0; i < 1000u; ++i) {
        const uint32_t st = rd32(obsVa + off + 0x08u);
        if (st & 1u) {
            if (st & 0x0eu) {
                return false;
            }
            *out = (uint8_t)(rd32(obsVa + off + 0x18u) & 0xffu);
            return true;
        }
        IODelay(2u);
    }
    return false;
}

bool spmiV8Write(uintptr_t rwVa, uint16_t apid, uint8_t reg, uint8_t val)
{
    const uint32_t off = 0x200u * (uint32_t)apid;
    if (off + 0x20u > kSpmiRwBytes) {
        return false;
    }
    wr32(rwVa + off + 0x10u, (uint32_t)val);
    dsbSy();
    wr32(rwVa + off + 0x00u, (0u << 27) | ((uint32_t)reg << 4));
    dsbSy();
    for (unsigned i = 0; i < 1000u; ++i) {
        const uint32_t st = rd32(rwVa + off + 0x08u);
        if (st & 1u) {
            return (st & 0x0eu) == 0u;
        }
        IODelay(2u);
    }
    return false;
}

/* SM8850P (kaanapali) pmih0108 eUSB2 repeater on SPMI bus 1, SID 7, 0xfd00:
 * Host mode requires FORCE_EN_5 (0xe8) bit 6 = 1 and FORCE_VAL_5 (0xed) bit 6 = 1
 * so the repeater keeps its 19.2 MHz reference clock running for Host HS link-up. */
void configureEusb2RepeaterHost(void)
{
    IOMemoryMap *coreMap = nullptr, *mapMap = nullptr, *ownMap = nullptr;
    IOMemoryMap *obsMap = nullptr, *rwMap = nullptr;
    uintptr_t coreVa = 0, mapVa = 0, ownVa = 0, obsVa = 0, rwVa = 0;
    if (!mapMmioRange(kSpmiCorePhys, kSpmiCoreBytes, &coreMap, &coreVa) ||
        !mapMmioRange(kSpmiMapPhys, kSpmiMapBytes, &mapMap, &mapVa) ||
        !mapMmioRange(kSpmiBus1OwnPhys, kSpmiBus1OwnBytes, &ownMap, &ownVa) ||
        !mapMmioRange(kSpmiObsPhys, kSpmiObsBytes, &obsMap, &obsVa) ||
        !mapMmioRange(kSpmiRwPhys, kSpmiRwBytes, &rwMap, &rwVa)) {
        printf("BALDUR UsbHost: SPMI v8 MMIO map failed; skipping eUSB2 repeater host clock\n");
        OSSafeReleaseNULL(coreMap);
        OSSafeReleaseNULL(mapMap);
        OSSafeReleaseNULL(ownMap);
        OSSafeReleaseNULL(obsMap);
        OSSafeReleaseNULL(rwMap);
        return;
    }

    const uint32_t ver = rd32(coreVa + 0x00u);
    const uint32_t bus0Count = rd32(coreVa + 0x04u) & 0x1fffu;
    const uint32_t bus1Count = rd32(coreVa + 0x08u) & 0x1fffu;
    const uint32_t mapMax = kSpmiMapBytes / 4u;
    const uint32_t ownMax = kSpmiBus1OwnBytes / 4u;

    uint16_t repApid = 0xffffu;
    uint32_t repOwner = 7u;
    for (uint32_t i = 0u; i < bus1Count && i < ownMax; ++i) {
        const uint32_t apid = bus0Count + i;
        if (apid >= mapMax) {
            break;
        }
        const uint32_t entry = rd32(mapVa + 4u * apid);
        if (entry == 0u || (entry & 0x1fffu) != kRepeaterPpid) {
            continue;
        }
        const uint32_t owner = rd32(ownVa + 4u * i) & 7u;
        if (repApid == 0xffffu || owner == 0u) {
            repApid = (uint16_t)apid;
            repOwner = owner;
            if (owner == 0u) {
                break;
            }
        }
    }

    if (repApid == 0xffffu) {
        printf("BALDUR UsbHost: eUSB2 repeater PPID 0x%03x not found on SPMI1 (ver=%#x bus0=%u bus1=%u)\n",
               kRepeaterPpid, ver, bus0Count, bus1Count);
    } else {
        uint8_t st0 = 0, en0 = 0, fe0 = 0, fv0 = 0;
        const bool r0 = spmiV8Read(obsVa, repApid, kRepStatus, &st0) &&
                        spmiV8Read(obsVa, repApid, kRepEnable, &en0) &&
                        spmiV8Read(obsVa, repApid, kRepForceEn5, &fe0) &&
                        spmiV8Read(obsVa, repApid, kRepForceVal5, &fv0);
        bool wOk = false;
        if (repOwner == 0u) {
            wOk = true;
            if ((en0 & kRepEnableBit) == 0u) {
                wOk = wOk && spmiV8Write(rwVa, repApid, kRepEnable, (uint8_t)(en0 | kRepEnableBit));
            }
            wOk = wOk && spmiV8Write(rwVa, repApid, kRepForceEn5, (uint8_t)(fe0 | kRepForce19p2));
            wOk = wOk && spmiV8Write(rwVa, repApid, kRepForceVal5, (uint8_t)(fv0 | kRepForce19p2));
            IODelay(100u);
        }
        uint8_t st1 = 0, en1 = 0, fe1 = 0, fv1 = 0;
        const bool r1 = spmiV8Read(obsVa, repApid, kRepStatus, &st1) &&
                        spmiV8Read(obsVa, repApid, kRepEnable, &en1) &&
                        spmiV8Read(obsVa, repApid, kRepForceEn5, &fe1) &&
                        spmiV8Read(obsVa, repApid, kRepForceVal5, &fv1);
        printf("BALDUR UsbHost: eUSB2 repeater apid=%u owner=EE%u before(ok=%u st=%02x en=%02x fe5=%02x fv5=%02x) "
               "wr=%u after(ok=%u st=%02x en=%02x fe5=%02x fv5=%02x)\n",
               repApid, repOwner, r0 ? 1u : 0u, st0, en0, fe0, fv0,
               wOk ? 1u : 0u, r1 ? 1u : 0u, st1, en1, fe1, fv1);
    }

    OSSafeReleaseNULL(coreMap);
    OSSafeReleaseNULL(mapMap);
    OSSafeReleaseNULL(ownMap);
    OSSafeReleaseNULL(obsMap);
    OSSafeReleaseNULL(rwMap);
}

/* Install a cache-coherent Write-Back Inner-Shareable 1:1 Stage-1 identity map
 * for APPS SMMU SID 0x40 covering BOTH low <4 GiB RAM [0x80000000, 0xfc000000)
 * (adopted by XNU for 32-bit DMA buffers like IOUSBHostDevice GET_DESCRIPTOR)
 * and high DDR [0x8c0000000, 0xc00000000) (13 GiB) using two 4 KiB pages
 * (page 0 = L1, page 1 = L2 for [0xc0000000, 0xfc000000), leaving the
 * 0xfc800000 GOP framebuffer unmapped). */
bool setupAppsSmmuIdentity(void)
{
    if (!gSmmuL1Desc) {
        gSmmuL1Desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) |
                static_cast<IOOptionBits>(kIOMemoryMapperNone) |
                static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            static_cast<mach_vm_size_t>(kSmmuPtBytes),
            ((1ull << 36) - 1ull) & ~4095ull);
        if (!gSmmuL1Desc) {
            printf("BALDUR UsbHost: SMMU identity PT alloc failed\n");
            return false;
        }
        if (gSmmuL1Desc->prepare() != kIOReturnSuccess) {
            printf("BALDUR UsbHost: SMMU identity PT prepare failed\n");
            OSSafeReleaseNULL(gSmmuL1Desc);
            return false;
        }
    }
    uint64_t *l1 = (uint64_t *)gSmmuL1Desc->getBytesNoCopy();
    IOByteCount segLen = 0;
    const uint64_t l1Pa = (uint64_t)gSmmuL1Desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!l1 || !l1Pa || segLen < kSmmuPtBytes || (l1Pa & 0xfffu) != 0u) {
        printf("BALDUR UsbHost: invalid SMMU PT va=%p pa=%#llx len=%llu\n",
               l1, (unsigned long long)l1Pa, (unsigned long long)segLen);
        return false;
    }
    uint64_t *l2_3g = l1 + 512u;
    const uint64_t l2Pa = l1Pa + 4096ull;
    memset(l1, 0, kSmmuPtBytes);
    l1[kLowDramL1Idx] = ((uint64_t)kLowDramL1Idx << 30) | kSmmuL1BlockWbIs;
    l1[kLow3gL1Idx] = l2Pa | kSmmuL1TableDesc;
    for (uint32_t m = 0u; m < kLow3gL2Blocks; ++m) {
        l2_3g[m] = (0xc0000000ull + ((uint64_t)m << 21)) | kSmmuL1BlockWbIs;
    }
    for (uint32_t g = kDramL1Start; g < kDramL1End; ++g) {
        l1[g] = ((uint64_t)g << 30) | kSmmuL1BlockWbIs;
    }
    cleanDcacheRange(l1, kSmmuPtBytes);

    IOMemoryMap *smmuMap = nullptr;
    uintptr_t smmu = 0;
    if (!mapMmioRange(kAppsSmmuPhys, kAppsSmmuBytes, &smmuMap, &smmu)) {
        printf("BALDUR UsbHost: APPS SMMU map failed\n");
        return false;
    }

    const uint32_t cr0 = rd32(smmu + 0x00u);
    const uint32_t id0 = rd32(smmu + 0x20u);
    const uint32_t id1 = rd32(smmu + 0x24u);
    const uint32_t id2 = rd32(smmu + 0x28u);
    const uint32_t streams = id0 & 0xffu;
    const uint32_t banks = id1 & 0xffu;
    const uint32_t stage2 = (id1 >> 16) & 0xffu;
    const uint32_t exids = (cr0 >> 3) & 1u;
    const uint32_t shift = (id1 & 0x80000000u) ? 16u : 12u;
    const uint32_t pages = 2u << ((id1 >> 28) & 7u);
    const uint32_t gr1 = 1u << shift;
    const uint32_t psRaw = (id2 & 15u) < ((id2 >> 4) & 15u) ? (id2 & 15u) : ((id2 >> 4) & 15u);
    const uint32_t ps = psRaw > 5u ? 5u : psRaw;

    if ((cr0 & 1u) != 0u || (id0 & 0x48000000u) != 0x48000000u || (id2 & 0x1000u) == 0u ||
        (exids && !(id0 & (1u << 8))) || streams == 0u || streams > 128u ||
        banks == 0u || banks > 128u || stage2 >= banks ||
        ((uint64_t)(pages + banks) << shift) > kAppsSmmuBytes) {
        printf("BALDUR UsbHost: SMMU ID unsupported cr0=%08x id0=%08x id1=%08x id2=%08x\n",
               cr0, id0, id1, id2);
        smmuMap->release();
        return false;
    }

    uint8_t used[128];
    uint8_t usedAsid[256];
    memset(used, 0, sizeof(used));
    memset(usedAsid, 0, sizeof(usedAsid));
    uint32_t slot = 0xffffffffu;
    uint32_t freeSlot = 0xffffffffu;
    uint32_t matches = 0u;
    uint32_t matchMask = 0u;
    uint32_t existingBank = 0xffffffffu;

    for (uint32_t i = 0u; i < streams; ++i) {
        const uint32_t v = rd32(smmu + kSmmuSmrBase + 4u * i);
        const uint32_t c = rd32(smmu + kSmmuS2crBase + 4u * i);
        const uint32_t valid = exids ? ((c >> 10) & 1u) : ((v >> 31) & 1u);
        if (!valid) {
            if (freeSlot == 0xffffffffu) {
                freeSlot = i;
            }
            continue;
        }
        const uint32_t mask = (v >> 16) & (exids ? 0xffffu : 0x7fffu);
        const uint32_t sid = v & (exids ? 0xffffu : 0x7fffu);
        if ((kUsbSmmuSid & ~mask) == (sid & ~mask)) {
            ++matches;
            slot = i;
            matchMask = mask;
            if ((c & 0x30000u) == 0u && (c & 0xffu) < banks) {
                existingBank = c & 0xffu;
            }
            continue;
        }
        if ((c & 0xffu) < banks) {
            used[c & 0xffu] = 1u;
        }
    }

    if (matches > 1u || (matches == 1u && matchMask != 0u)) {
        printf("BALDUR UsbHost: SMMU SID 0x%x ambiguous matches=%u mask=%#x\n",
               kUsbSmmuSid, matches, matchMask);
        smmuMap->release();
        return false;
    }
    if (matches == 0u) {
        if (freeSlot == 0xffffffffu) {
            printf("BALDUR UsbHost: SMMU no free stream slot\n");
            smmuMap->release();
            return false;
        }
        slot = freeSlot;
    }

    for (uint32_t b = 0u; b < banks; ++b) {
        if (!used[b]) {
            continue;
        }
        const uint32_t cbar = rd32(smmu + gr1 + 4u * b);
        if (((cbar >> 16) & 3u) == 3u && ((cbar >> 8) & 0xffu) < banks) {
            used[(cbar >> 8) & 0xffu] = 1u;
        }
        const uint32_t cb = (pages + b) << shift;
        if ((rd32(smmu + cb) & 1u) != 0u) {
            usedAsid[(rd32(smmu + cb + 0x24u) >> 16) & 0xffu] = 1u;
            usedAsid[(rd32(smmu + cb + 0x2cu) >> 16) & 0xffu] = 1u;
        }
    }

    uint32_t bank = (existingBank != 0xffffffffu && existingBank > stage2 && existingBank < banks && !used[existingBank])
                        ? existingBank
                        : 0xffffffffu;
    if (bank == 0xffffffffu && banks > stage2 + 1u) {
        for (uint32_t i = banks - 1u; i-- > stage2;) {
            if (i == 0u || used[i]) {
                continue;
            }
            const uint32_t cb = (pages + i) << shift;
            if ((rd32(smmu + cb) & 1u) != 0u) {
                continue;
            }
            if ((rd32(smmu + cb + 0x58u) & kSmmuFsrFaultMask) == 0u) {
                bank = i;
                break;
            }
        }
    }
    if (bank == 0xffffffffu) {
        printf("BALDUR UsbHost: SMMU no free context bank for SID 0x%x\n", kUsbSmmuSid);
        smmuMap->release();
        return false;
    }

    uint32_t asid = (bank < 256u && !usedAsid[bank]) ? bank : 0u;
    if (asid == 0u) {
        for (uint32_t a = 1u; a < 256u; ++a) {
            if (!usedAsid[a]) {
                asid = a;
                break;
            }
        }
    }

    const uint32_t cb = (pages + bank) << shift;
    const uint64_t ttbr0 = l1Pa | ((uint64_t)asid << 48);
    const uint32_t tcr = 0x0080351cu;          /* T0SZ=28 (36-bit), WB WA IS, 4K, EPD1=1 */
    const uint32_t tcr2 = 0x00038000u | ps;    /* SEP=7 (bits 17:15), PA=ps */

    wr32(smmu + cb, 0u);                       /* disable CB while reprogramming */
    dsbSy();
    wr32(smmu + gr1 + 0x800u + 4u * bank, 1u); /* CBA2R = 1 (AArch64) */
    dsbSy();
    wr32(smmu + gr1 + 4u * bank, kSmmuCbarBypass); /* CBAR = 0x1f300 (Stage-1) */
    dsbSy();
    wr32(smmu + cb + 0x58u, 0xffffffffu);      /* clear stale FSR */
    wr32(smmu + cb + 0x20u, (uint32_t)ttbr0);
    wr32(smmu + cb + 0x24u, (uint32_t)(ttbr0 >> 32));
    wr32(smmu + cb + 0x28u, 0u);
    wr32(smmu + cb + 0x2cu, 0u);
    wr32(smmu + cb + 0x30u, tcr);
    wr32(smmu + cb + 0x10u, tcr2);
    wr32(smmu + cb + 0x38u, 0x000000ffu);      /* MAIR0 Attr0 = Normal WB RW-Allocate */
    wr32(smmu + cb + 0x3cu, 0u);
    dsbSy();

    wr32(smmu + cb + 0x618u, kSmmuQcomDummyVal); /* TLBIALL (non-WZR for qsmmu) */
    wr32(smmu + cb + 0x7f0u, kSmmuQcomDummyVal); /* TLBSYNC */
    for (unsigned i = 0; i < 1000u && (rd32(smmu + cb + 0x7f4u) & 1u) != 0u; ++i) {
        IODelay(1u);
    }
    wr32(smmu + cb, 0x1027u);                    /* SCTLR = ASIDPNE|CFRE|AFE|TRE|M */
    dsbSy();
    wr32(smmu + cb + 0x618u, kSmmuQcomDummyVal);
    wr32(smmu + cb + 0x7f0u, kSmmuQcomDummyVal);
    for (unsigned i = 0; i < 1000u && (rd32(smmu + cb + 0x7f4u) & 1u) != 0u; ++i) {
        IODelay(1u);
    }

    if (exids) {
        wr32(smmu + kSmmuSmrBase + 4u * slot, kUsbSmmuSid);
        dsbSy();
        wr32(smmu + kSmmuS2crBase + 4u * slot, bank | (1u << 10));
    } else {
        wr32(smmu + kSmmuS2crBase + 4u * slot, bank);
        dsbSy();
        wr32(smmu + kSmmuSmrBase + 4u * slot, 0x80000000u | kUsbSmmuSid);
    }
    dsbSy();
    wr32(smmu + 0x68u, kSmmuQcomDummyVal);       /* TLBIALLNSNH */
    wr32(smmu + 0x70u, kSmmuQcomDummyVal);       /* sTLBGSYNC */
    for (unsigned i = 0; i < 1000u && (rd32(smmu + 0x74u) & 1u) != 0u; ++i) {
        IODelay(1u);
    }

    OSSafeReleaseNULL(gSmmuCbMap);
    gSmmuCbVa = 0;
    (void)mapMmioRange(kAppsSmmuPhys + cb, 0x1000u, &gSmmuCbMap, &gSmmuCbVa);

    printf("BALDUR UsbHost: SMMU SID 0x%x WB identity S1 (low+high) slot=%u bank=%u asid=%u l1=%#llx l2=%#llx sctlr=%#x tcr=%#x tcr2=%#x fsr=%#x\n",
           kUsbSmmuSid, slot, bank, asid, (unsigned long long)l1Pa, (unsigned long long)l2Pa,
           rd32(smmu + cb), rd32(smmu + cb + 0x30u), rd32(smmu + cb + 0x10u), rd32(smmu + cb + 0x58u));
    smmuMap->release();
    return true;
}

bool setupAppsSmmuBypass(void)
{
    IOMemoryMap *smmuMap = nullptr;
    uintptr_t smmu = 0;
    if (!mapMmioRange(kAppsSmmuPhys, kAppsSmmuBytes, &smmuMap, &smmu)) {
        printf("BALDUR UsbHost: APPS SMMU map failed\n");
        return false;
    }

    const uint32_t cr0 = rd32(smmu + 0x00u);
    const uint32_t id0 = rd32(smmu + 0x20u);
    const uint32_t id1 = rd32(smmu + 0x24u);
    const uint32_t id2 = rd32(smmu + 0x28u);
    const uint32_t streams = id0 & 0xffu;
    const uint32_t banks = id1 & 0xffu;
    const uint32_t stage2 = (id1 >> 16) & 0xffu;
    const uint32_t exids = (cr0 >> 3) & 1u;
    const uint32_t shift = (id1 & 0x80000000u) ? 16u : 12u;
    const uint32_t pages = 2u << ((id1 >> 28) & 7u);
    const uint32_t gr1 = 1u << shift;

    if ((cr0 & 1u) != 0u || (id0 & 0x48000000u) != 0x48000000u || (id2 & 0x1000u) == 0u ||
        (exids && !(id0 & (1u << 8))) || streams == 0u || streams > 128u ||
        banks == 0u || banks > 128u || stage2 >= banks ||
        ((uint64_t)(pages + banks) << shift) > kAppsSmmuBytes) {
        printf("BALDUR UsbHost: SMMU ID unsupported cr0=%08x id0=%08x id1=%08x id2=%08x\n",
               cr0, id0, id1, id2);
        smmuMap->release();
        return false;
    }

    uint8_t used[128];
    memset(used, 0, sizeof(used));
    uint32_t slot = 0xffffffffu;
    uint32_t freeSlot = 0xffffffffu;
    uint32_t matches = 0u;
    uint32_t matchMask = 0u;

    for (uint32_t i = 0u; i < streams; ++i) {
        const uint32_t v = rd32(smmu + kSmmuSmrBase + 4u * i);
        const uint32_t c = rd32(smmu + kSmmuS2crBase + 4u * i);
        const uint32_t valid = exids ? ((c >> 10) & 1u) : ((v >> 31) & 1u);
        if (!valid) {
            if (freeSlot == 0xffffffffu) {
                freeSlot = i;
            }
            continue;
        }
        if ((c & 0xffu) < banks) {
            used[c & 0xffu] = 1u;
        }
        const uint32_t mask = (v >> 16) & (exids ? 0xffffu : 0x7fffu);
        const uint32_t sid = v & (exids ? 0xffffu : 0x7fffu);
        if ((kUsbSmmuSid & ~mask) == (sid & ~mask)) {
            ++matches;
            slot = i;
            matchMask = mask;
        }
    }

    if (matches > 1u || (matches == 1u && matchMask != 0u)) {
        printf("BALDUR UsbHost: SMMU SID 0x%x ambiguous matches=%u mask=%#x\n",
               kUsbSmmuSid, matches, matchMask);
        smmuMap->release();
        return false;
    }
    if (matches == 0u) {
        if (freeSlot == 0xffffffffu) {
            printf("BALDUR UsbHost: SMMU no free stream slot\n");
            smmuMap->release();
            return false;
        }
        slot = freeSlot;
    }

    for (uint32_t i = 0u; i < banks; ++i) {
        if (!used[i]) {
            continue;
        }
        const uint32_t cbar = rd32(smmu + gr1 + 4u * i);
        if (((cbar >> 16) & 3u) == 3u && ((cbar >> 8) & 0xffu) < banks) {
            used[(cbar >> 8) & 0xffu] = 1u;
        }
    }

    uint32_t bank = 0xffffffffu;
    if (banks > stage2 + 1u) {
        for (uint32_t i = banks - 1u; i-- > stage2;) {
            if (i == 0u || used[i]) {
                continue;
            }
            const uint32_t cb = (pages + i) << shift;
            if ((rd32(smmu + cb) & 1u) != 0u) {
                continue;
            }
            if ((rd32(smmu + cb + 0x58u) & kSmmuFsrFaultMask) == 0u) {
                bank = i;
                break;
            }
        }
    }
    if (bank == 0xffffffffu) {
        printf("BALDUR UsbHost: SMMU no free context bank for SID 0x%x\n", kUsbSmmuSid);
        smmuMap->release();
        return false;
    }

    const uint32_t cb = (pages + bank) << shift;
    wr32(smmu + gr1 + 0x800u + 4u * bank, 1u);           /* CBA2R = 1 */
    dsbSy();
    wr32(smmu + gr1 + 4u * bank, kSmmuCbarBypass);        /* CBAR = 0x1f300 */
    dsbSy();
    wr32(smmu + cb + 0x58u, 0xffffffffu);                 /* clear stale FSR */
    wr32(smmu + cb, 0u);                                  /* SCTLR = 0 (1:1 bypass) */
    dsbSy();

    if (exids) {
        wr32(smmu + kSmmuSmrBase + 4u * slot, kUsbSmmuSid);
        dsbSy();
        wr32(smmu + kSmmuS2crBase + 4u * slot, bank | (1u << 10));
    } else {
        wr32(smmu + kSmmuS2crBase + 4u * slot, bank);
        dsbSy();
        wr32(smmu + kSmmuSmrBase + 4u * slot, 0x80000000u | kUsbSmmuSid);
    }
    dsbSy();

    printf("BALDUR UsbHost: SMMU SID 0x%x direct bypass slot=%u bank=%u (CBA2R=1 CBAR=0x%x SCTLR=0)\n",
           kUsbSmmuSid, slot, bank, kSmmuCbarBypass);
    smmuMap->release();
    return true;
}

void selectUsbPort(uint32_t port)
{
    const uint32_t sel = port ? 1u : 0u;
    if (!gTlmmVa) {
        return;
    }
    const uint32_t io = (rd32(gTlmmVa + 0x04u) & ~(1u << 1)) | (sel << 1);
    wr32(gTlmmVa + 0x04u, io);
    dsbSy();
    /* Preserve drive [8:6], set func=0 [5:2], pull-down=1 [1:0], OE=1 (bit 9). */
    const uint32_t cfg = (rd32(gTlmmVa + 0x00u) & ~((0xfu << 2) | 0x3u)) | 0x1u | (1u << 9);
    wr32(gTlmmVa + 0x00u, cfg);
    dsbSy();
    gActivePort = sel;
    printf("BALDUR UsbHost: TLMM GPIO %u -> %u (%s)\n",
           kUsbMuxGpio, sel, sel ? "long-edge side HS" : "short-edge bottom SS+HS");
}

bool switchDwc3ToHost(uint32_t *outMaxPorts, uintptr_t *outOpBase)
{
    const uint32_t gsnpsid = rd32(gDwcVa + kDwcGsnpsid);
    const uint32_t ip = gsnpsid >> 16;
    if (ip != 0x5533u && ip != 0x3331u && ip != 0x3332u) {
        printf("BALDUR UsbHost: unexpected DWC3 GSNPSID=%08x\n", gsnpsid);
        return false;
    }

    /* Mask DWC3 device event interrupt during role transition. */
    wr32(gDwcVa + kDwcGevntSiz0, rd32(gDwcVa + kDwcGevntSiz0) | (1u << 31));
    dsbSy();

    /* 1. Clear DCTL.RUN_STOP (bit 31 at 0xc704), wait DSTS.DEVCTRLHLT (bit 22 at 0xc70c) up to 50 ms. */
    uint32_t dctl = rd32(gDwcVa + kDwcDctl) & ~(0xfu << 5);
    if (dctl & (1u << 31)) {
        wr32(gDwcVa + kDwcDctl, dctl & ~(1u << 31));
        dsbSy();
    }
    bool halted = false;
    for (unsigned t = 0; t < 500u; ++t) {
        if (rd32(gDwcVa + kDwcDsts) & (1u << 22)) {
            halted = true;
            break;
        }
        IODelay(100u);
    }
    if (!halted) {
        printf("BALDUR UsbHost: warning DWC3 DSTS.DEVCTRLHLT not set within 50 ms (dsts=%08x)\n",
               rd32(gDwcVa + kDwcDsts));
    }

    /* 2. Clear QSCRATCH device VBUS overrides, wake BOTH USB2 and USB3 PHY
     * interfaces (GUSB3PIPECTL.SUSPHY MUST be 0 during CSFTRST!), and route
     * UTMI clock as PIPE clock in QSCRATCH_GENERAL_CFG (0x08) before
     * CSFTRST/HCRST so SM8850P DWC3 never stalls without QMP PIPE clock. */
    wr32(gQsVa + 0x10u, rd32(gQsVa + 0x10u) & ~((1u << 20) | (1u << 28)));
    dsbSy();
    wr32(gQsVa + 0x30u, rd32(gQsVa + 0x30u) & ~(1u << 24));
    dsbSy();
    wr32(gDwcVa + kDwcGctl, rd32(gDwcVa + kDwcGctl) | (1u << 0));
    wr32(gDwcVa + kDwcGusb2PhyCfg, rd32(gDwcVa + kDwcGusb2PhyCfg) & ~((1u << 6) | (1u << 8)));
    wr32(gDwcVa + kDwcGusb3PipeCtl, rd32(gDwcVa + kDwcGusb3PipeCtl) & ~(1u << 17));
    dsbSy();
    wr32(gQsVa + 0x08u, rd32(gQsVa + 0x08u) | (1u << 8));
    dsbSy();
    IODelay(200u);
    wr32(gQsVa + 0x08u, rd32(gQsVa + 0x08u) | (1u << 0) | (1u << 3));
    dsbSy();
    IODelay(200u);
    wr32(gQsVa + 0x08u, rd32(gQsVa + 0x08u) & ~(1u << 8));
    dsbSy();
    IOSleep(1u);

    /* 3. Pulse DCTL.CSFTRST (bit 30 at 0xc704), wait clear up to 250 ms. */
    dctl = (rd32(gDwcVa + kDwcDctl) & ~((1u << 31) | (0xfu << 5))) | (1u << 30);
    wr32(gDwcVa + kDwcDctl, dctl);
    dsbSy();
    bool csftrstOk = false;
    for (unsigned t = 0; t < 250u; ++t) {
        if ((rd32(gDwcVa + kDwcDctl) & (1u << 30)) == 0u) {
            csftrstOk = true;
            break;
        }
        IOSleep(1u);
    }
    if (!csftrstOk) {
        gUsbHostStep = "dwc3-csftrst-to";
        gUsbHostErr = rd32(gDwcVa + kDwcDctl);
        printf("BALDUR UsbHost: DCTL.CSFTRST timeout (dctl=%08x)\n", gUsbHostErr);
        return false;
    }
    IOSleep(50u);

    /* 4. Clear GUSB2PHYCFG (0xc200) SUSPHY/ENBLSLPM; clear GUSB3PIPECTL (0xc2c0) SUSPHY. */
    wr32(gDwcVa + kDwcGusb2PhyCfg, rd32(gDwcVa + kDwcGusb2PhyCfg) & ~((1u << 6) | (1u << 8)));
    dsbSy();
    wr32(gDwcVa + kDwcGusb3PipeCtl, rd32(gDwcVa + kDwcGusb3PipeCtl) & ~(1u << 17));
    dsbSy();

    /* 5. Set GCTL (0xc110): PRTCAPDIR=1 (bits 13:12 = 1), DSBLCLKGTNG=1 (bit 0). */
    uint32_t gctl = rd32(gDwcVa + kDwcGctl);
    gctl = (gctl & ~(3u << 12)) | (1u << 12) | (1u << 0);
    wr32(gDwcVa + kDwcGctl, gctl);
    dsbSy();

    /* 6. Set GUCTL (0xc12c) HSTINAUTORETRY (bit 14); set GUCTL1 (0xc11c) RESUME_OPMODE_HS_HOST (bit 10). */
    wr32(gDwcVa + kDwcGuctl, rd32(gDwcVa + kDwcGuctl) | (1u << 14));
    dsbSy();
    wr32(gDwcVa + kDwcGuctl1, rd32(gDwcVa + kDwcGuctl1) | (1u << 10));
    dsbSy();

    bool curmodHost = false;
    for (unsigned t = 0; t < 100u; ++t) {
        if ((rd32(gDwcVa + kDwcGsts) & 3u) == 1u) {
            curmodHost = true;
            break;
        }
        IODelay(100u);
    }

    /* 7. Halt xHCI (USBCMD bit 0 = 0, wait USBSTS bit 0 = 1) and run HCRST (USBCMD bit 1 = 1, wait HCRST==0 && CNR==0). */
    const uint32_t capLen = rd32(gDwcVa + 0x00u) & 0xffu;
    const uint32_t hcsParams1 = rd32(gDwcVa + 0x04u);
    const uint32_t maxPorts = (hcsParams1 >> 24) & 0xffu;
    if (capLen < 0x20u || capLen >= 0x400u || maxPorts == 0u) {
        printf("BALDUR UsbHost: invalid xHCI capLen=%#x maxPorts=%u\n", capLen, maxPorts);
        return false;
    }
    const uintptr_t op = gDwcVa + capLen;

    for (unsigned t = 0; t < 500u; ++t) {
        if ((rd32(op + kXhciOpUsbSts) & (1u << 11)) == 0u) {
            break;
        }
        IOSleep(1u);
    }

    if ((rd32(op + kXhciOpUsbSts) & 1u) == 0u) {
        wr32(op + kXhciOpUsbCmd, rd32(op + kXhciOpUsbCmd) & ~((1u << 0) | (1u << 2)));
        dsbSy();
        bool xhciHalted = false;
        for (unsigned t = 0; t < 100u; ++t) {
            if (rd32(op + kXhciOpUsbSts) & 1u) {
                xhciHalted = true;
                break;
            }
            IOSleep(1u);
        }
        if (!xhciHalted) {
            gUsbHostStep = "xhci-halt-to";
            gUsbHostErr = rd32(op + kXhciOpUsbSts);
            printf("BALDUR UsbHost: xHCI halt timeout (usbsts=%08x)\n", gUsbHostErr);
            return false;
        }
    }

    wr32(op + kXhciOpUsbCmd, (rd32(op + kXhciOpUsbCmd) & ~((1u << 0) | (1u << 2))) | (1u << 1));
    dsbSy();
    IOSleep(1u);

    bool hcrstDone = false;
    for (unsigned t = 0; t < 1000u; ++t) {
        const uint32_t cmd = rd32(op + kXhciOpUsbCmd);
        const uint32_t sts = rd32(op + kXhciOpUsbSts);
        if ((cmd & (1u << 1)) == 0u && (sts & (1u << 11)) == 0u) {
            hcrstDone = true;
            break;
        }
        IOSleep(1u);
    }
    if (!hcrstDone) {
        gUsbHostStep = "xhci-hcrst-to";
        gUsbHostErr = rd32(op + kXhciOpUsbSts);
        printf("BALDUR UsbHost: xHCI HCRST/CNR timeout (cmd=%08x sts=%08x)\n",
               rd32(op + kXhciOpUsbCmd), gUsbHostErr);
        return false;
    }

    gUsbHostPorts = maxPorts;
    gUsbHostPortsc0 = rd32(op + kXhciOpPortBase);
    printf("BALDUR UsbHost: DWC3 host switch OK (gsnpsid=%08x gsts=%08x curmod=%u cap=%#x ports=%u portsc0=%08x)\n",
           gsnpsid, rd32(gDwcVa + kDwcGsts), curmodHost ? 1u : 0u, capLen, maxPorts, gUsbHostPortsc0);
    *outMaxPorts = maxPorts;
    *outOpBase = op;
    return true;
}

void ensureUsbHostStackLoaded(void)
{
    const OSReturn rc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBHostFamily");
    IOService *resources = nullptr;
    const char *const names[2] = {"AppleUSBHostResources", "AppleUSBHostResourcesTypeC"};
    for (unsigned i = 0; i < 2u && !resources; ++i) {
        OSDictionary *match = IOService::serviceMatching(names[i]);
        if (match) {
            resources = IOService::waitForMatchingService(match, 2ull * kSecondScale);
            match->release();
        }
    }
    printf("BALDUR UsbHost: IOUSBHostFamily load=%#x resources=%s\n",
           rc, resources ? resources->getMetaClass()->getClassName() : "none (non-fatal)");
    OSSafeReleaseNULL(resources);
}

void runAutoPortWatchLoop(uintptr_t opBase, uint32_t maxPorts)
{
    const uint32_t count = maxPorts < 16u ? maxPorts : 16u;
    bool everConnected = false;
    bool loggedOnce = false;
    uint64_t lastConnectedMs = nowMs();

    printf("BALDUR UsbHost: auto port mux watch active (ports=%u, interval=4s)\n", count);
    for (;;) {
        IOSleep(4000u);
        const uint32_t usbcmd = rd32(opBase + kXhciOpUsbCmd);
        const uint32_t usbsts = rd32(opBase + kXhciOpUsbSts);
        uint32_t smmuFsr = 0u;
        if (gSmmuCbVa) {
            smmuFsr = rd32(gSmmuCbVa + 0x58u);
            if ((smmuFsr & kSmmuFsrFaultMask) != 0u) {
                const uint64_t far = (uint64_t)rd32(gSmmuCbVa + 0x60u) |
                                     ((uint64_t)rd32(gSmmuCbVa + 0x64u) << 32);
                const uint32_t fsynr0 = rd32(gSmmuCbVa + 0x68u);
                printf("BALDUR UsbHost: SMMU FAULT fsr=%08x far=%#llx fsynr0=%08x cmd=%08x sts=%08x irq(hw=%llu del=%llu poll=%u)\n",
                       smmuFsr, (unsigned long long)far, fsynr0, usbcmd, usbsts,
                       (unsigned long long)__atomic_load_n(&gIrq.hwEntries, __ATOMIC_RELAXED),
                       (unsigned long long)__atomic_load_n(&gIrq.delivered, __ATOMIC_RELAXED),
                       __atomic_load_n(&gIrq.polled, __ATOMIC_RELAXED));
                wr32(gSmmuCbVa + 0x58u, smmuFsr);
                dsbSy();
            }
        }
        bool anyConnected = false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t portsc = rd32(opBase + kXhciOpPortBase + kXhciOpPortStride * i);
            if (i == 0u) {
                gUsbHostPortsc0 = portsc;
            }
            if (portsc & 1u) { /* CCS */
                anyConnected = true;
                gUsbHostPortsc0 = portsc;
                break;
            }
        }
        if (!loggedOnce || (usbsts & ((1u << 12) | (1u << 2))) != 0u) {
            loggedOnce = true;
            printf("BALDUR UsbHost: watch cmd=%08x sts=%08x fsr=%08x portsc0=%08x irq(hw=%llu del=%llu poll=%u)\n",
                   usbcmd, usbsts, smmuFsr, gUsbHostPortsc0,
                   (unsigned long long)__atomic_load_n(&gIrq.hwEntries, __ATOMIC_RELAXED),
                   (unsigned long long)__atomic_load_n(&gIrq.delivered, __ATOMIC_RELAXED),
                   __atomic_load_n(&gIrq.polled, __ATOMIC_RELAXED));
        }
        const uint64_t now = nowMs();
        if (anyConnected) {
            everConnected = true;
            lastConnectedMs = now;
            continue;
        }
        if (!everConnected || (now - lastConnectedMs) > 8000ull) {
            const uint32_t nextPort = gActivePort ? 0u : 1u;
            selectUsbPort(nextPort);
            everConnected = false;
        }
    }
}

}  // namespace

class BaldurUsbHostNub : public IOService {
    OSDeclareDefaultStructors(BaldurUsbHostNub)

public:
    IOReturn getInterruptType(int source, int *interruptType) override;
    IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon) override;
    IOReturn unregisterInterrupt(int source) override;
    IOReturn enableInterrupt(int source) override;
    IOReturn disableInterrupt(int source) override;
};
OSDefineMetaClassAndStructors(BaldurUsbHostNub, IOService)

IOReturn BaldurUsbHostNub::getInterruptType(int source, int *interruptType)
{
    if (source != 0 || !interruptType) {
        return kIOReturnNoInterrupt;
    }
    *interruptType = kIOInterruptTypeLevel;
    return kIOReturnSuccess;
}

IOReturn BaldurUsbHostNub::registerInterrupt(
    int source, OSObject *target, IOInterruptAction handler, void *refCon)
{
    if (source != 0 || !handler) {
        return kIOReturnNoInterrupt;
    }
    if (__atomic_load_n(&gIrq.action, __ATOMIC_ACQUIRE) != nullptr) {
        return kIOReturnNoResources;
    }
    __atomic_store_n(&gIrq.enabled, 0u, __ATOMIC_SEQ_CST);
    if (!__atomic_exchange_n(&gIrq.hwTried, 1u, __ATOMIC_ACQ_REL)) {
        uint32_t wantHwIrq = 1u;
        (void)PE_parse_boot_argn("baldur-usbhost-irq", &wantHwIrq, sizeof(wantHwIrq));
        if (wantHwIrq && armcpu_spi_attach && armcpu_spi_mask) {
            uint64_t winTicks = 0;
            nanoseconds_to_absolutetime(100ull * 1000000ull, &winTicks);
            gIrq.stormWindowTicks = winTicks;
            gIrq.stormWindowStart = mach_absolute_time();
            gIrq.stormCount = 0u;
            uint32_t rb = 0;
            uint64_t router = 0;
            const IOReturn rc = armcpu_spi_attach(kDwc3GicIntid, false, xhciPrimaryIrq, nullptr, &rb, &router);
            if (rc == kIOReturnSuccess) {
                (void)armcpu_spi_mask(kDwc3GicIntid, true);
                __atomic_store_n(&gIrq.hwAttached, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gIrq.polled, 0u, __ATOMIC_RELEASE);
                printf("BALDUR UsbHost: GIC SPI 133 (INTID %u, level) attached rb=%#x router=%#llx\n",
                       kDwc3GicIntid, rb, (unsigned long long)router);
            } else {
                __atomic_store_n(&gIrq.polled, 1u, __ATOMIC_RELEASE);
                printf("BALDUR UsbHost: GIC SPI 133 attach rc=%#x; using 1ms polled IRQ\n", (unsigned)rc);
            }
        } else {
            __atomic_store_n(&gIrq.polled, 1u, __ATOMIC_RELEASE);
        }
    }
    if (__atomic_load_n(&gIrq.hwAttached, __ATOMIC_ACQUIRE) && armcpu_spi_mask) {
        (void)armcpu_spi_mask(kDwc3GicIntid, true);
    }
    gIrq.target = target;
    gIrq.refCon = refCon;
    gIrq.nub = this;
    __atomic_store_n(&gIrq.action, handler, __ATOMIC_RELEASE);
    ensurePollThreadStarted();
    return kIOReturnSuccess;
}

IOReturn BaldurUsbHostNub::unregisterInterrupt(int source)
{
    if (source != 0) {
        return kIOReturnNoInterrupt;
    }
    if (__atomic_load_n(&gIrq.action, __ATOMIC_ACQUIRE) != nullptr && gIrq.nub != this) {
        return kIOReturnSuccess;
    }
    __atomic_store_n(&gIrq.enabled, 0u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gIrq.hwAttached, __ATOMIC_ACQUIRE) && armcpu_spi_mask) {
        (void)armcpu_spi_mask(kDwc3GicIntid, true);
    }
    for (unsigned i = 0; i < 1000u && __atomic_load_n(&gIrq.inFlight, __ATOMIC_SEQ_CST) != 0u; ++i) {
        IOSleep(1u);
    }
    const bool idle = __atomic_load_n(&gIrq.inFlight, __ATOMIC_SEQ_CST) == 0u;
    __atomic_store_n(&gIrq.action, (IOInterruptAction)nullptr, __ATOMIC_RELEASE);
    gIrq.target = nullptr;
    gIrq.refCon = nullptr;
    gIrq.nub = nullptr;
    return idle ? kIOReturnSuccess : kIOReturnBusy;
}

IOReturn BaldurUsbHostNub::enableInterrupt(int source)
{
    if (source != 0) {
        return kIOReturnNoInterrupt;
    }
    if (__atomic_load_n(&gIrq.closed, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&gIrq.action, __ATOMIC_ACQUIRE) == nullptr ||
        gIrq.nub != this) {
        return __atomic_load_n(&gIrq.action, __ATOMIC_ACQUIRE) ? kIOReturnNotReady : kIOReturnNoInterrupt;
    }
    __atomic_store_n(&gIrq.enabled, 1u, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&gIrq.polled, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&gIrq.hwAttached, __ATOMIC_ACQUIRE) && armcpu_spi_mask) {
        (void)armcpu_spi_mask(kDwc3GicIntid, false);
    } else {
        thread_wakeup((event_t)&gIrqWaitToken);
    }
    return kIOReturnSuccess;
}

IOReturn BaldurUsbHostNub::disableInterrupt(int source)
{
    if (source != 0) {
        return kIOReturnNoInterrupt;
    }
    if (__atomic_load_n(&gIrq.action, __ATOMIC_ACQUIRE) != nullptr && gIrq.nub != this) {
        return kIOReturnSuccess;
    }
    __atomic_store_n(&gIrq.enabled, 0u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gIrq.hwAttached, __ATOMIC_ACQUIRE) && armcpu_spi_mask) {
        (void)armcpu_spi_mask(kDwc3GicIntid, true);
    }
    return kIOReturnSuccess;
}

namespace {

void usbHostWorker(void *, wait_result_t)
{
    uint32_t delaySec = 8u;
    if (PE_parse_boot_argn("baldur-usbhost-delay", &delaySec, sizeof(delaySec))) {
        if (delaySec > 600u) {
            delaySec = 600u;
        }
    }
    gUsbHostStep = "delay";
    if (delaySec > 0u) {
        IOSleep(delaySec * 1000u);
    }

    /* Smart coexistence (baldur-usbhost=1): while a PC host is actively attached
     * to BaldurUsbCdc (live logs + remote EDL/reboot console), hold off taking
     * over DWC3 until the PC is unplugged (2 consecutive idle polls) or the
     * user sends the 'host' command over CDC. baldur-usbhost=2 forces immediate
     * takeover regardless of CDC state. */
    if (gUsbHostMode == 1u && baldur_usb_cdc_ready && baldur_usb_cdc_ready() &&
        baldur_usb_cdc_pc_connected) {
        unsigned detachedStreak = 0u;
        for (;;) {
            if (baldur_usb_cdc_host_requested && baldur_usb_cdc_host_requested()) {
                printf("BALDUR UsbHost: CDC 'host' command received, starting host takeover\n");
                break;
            }
            if (baldur_usb_cdc_pc_connected()) {
                gUsbHostStep = "cdc-held";
                detachedStreak = 0u;
            } else {
                ++detachedStreak;
                if (detachedStreak >= 2u) {
                    printf("BALDUR UsbHost: no PC CDC host attached, switching DWC3 to xHCI Host\n");
                    break;
                }
            }
            IOSleep(1000u);
        }
    }

    gUsbHostStep = "wait-platform";
    IOService *platform = IOService::getPlatform();
    for (unsigned tries = 0; !platform && tries < 50u; ++tries) {
        IOSleep(100u);
        platform = IOService::getPlatform();
    }
    if (!platform) {
        gUsbHostStep = "no-platform";
        printf("BALDUR UsbHost: IOPlatformExpert unavailable\n");
        thread_terminate(current_thread());
        return;
    }

    /* (a) Register the 3 missing macOS 27.3 USB HID IOCatalogue personalities. */
    gUsbHostStep = "hid-cat";
    registerUsbHidPersonalities();

    /* (b) Quiesce BaldurUsbCdc and install SID 0x40 cache-coherent WB identity
     * Stage-1 domain (baldur-usbhost-smmu=2, default) or legacy bypass (=1). */
    gUsbHostStep = "smmu-setup";
    if (baldur_usb_cdc_quiesce) {
        baldur_usb_cdc_quiesce();
    }
    uint32_t smmuMode = 2u;
    (void)PE_parse_boot_argn("baldur-usbhost-smmu", &smmuMode, sizeof(smmuMode));
    bool smmuOk = false;
    if (smmuMode == 1u) {
        const int cdcBypassRc = baldur_usb_cdc_smmu_bypass ? baldur_usb_cdc_smmu_bypass() : -1;
        if (cdcBypassRc == 0) {
            printf("BALDUR UsbHost: BaldurUsbCdc flipped SID 0x40 CB to SCTLR=0 bypass\n");
            smmuOk = true;
        } else {
            smmuOk = setupAppsSmmuBypass();
        }
    } else {
        smmuOk = setupAppsSmmuIdentity();
        if (!smmuOk) {
            printf("BALDUR UsbHost: WB identity S1 failed; falling back to SMMU bypass\n");
            const int cdcBypassRc = baldur_usb_cdc_smmu_bypass ? baldur_usb_cdc_smmu_bypass() : -1;
            smmuOk = (cdcBypassRc == 0) || setupAppsSmmuBypass();
        }
    }
    if (!smmuOk) {
        gUsbHostStep = "smmu-fail";
        printf("BALDUR UsbHost: APPS SMMU setup failed; aborting host takeover\n");
        thread_terminate(current_thread());
        return;
    }

    /* (b2) Enable pmih0108 eUSB2 repeater Host-mode 19.2 MHz clock over SPMI1 v8. */
    gUsbHostStep = "eusb2-rep";
    configureEusb2RepeaterHost();

    /* (c) Map DWC3 (0x0a600000, 0x10000), QSCRATCH (0x0a6f8800), TLMM GPIO 30 (0x0f100000 + 30*0x1000). */
    gUsbHostStep = "mmio-map";
    if (!mapMmioRange(kDwc3Phys, kDwc3MapBytes, &gDwcMap, &gDwcVa) ||
        !mapMmioRange(kQscratchPhys, 0x100u, &gQsMap, &gQsVa) ||
        !mapMmioRange(kTlmmBasePhys + (uint64_t)kUsbMuxGpio * 0x1000ull, 0x1000u, &gTlmmMap, &gTlmmVa)) {
        gUsbHostStep = "mmio-fail";
        printf("BALDUR UsbHost: MMIO map failed\n");
        thread_terminate(current_thread());
        return;
    }

    /* (d) Select initial USB-C port on TLMM GPIO 30. */
    gUsbHostStep = "port-mux";
    uint32_t portArg = 2u;
    if (PE_parse_boot_argn("baldur-usb-port", &portArg, sizeof(portArg))) {
        gPortMode = (portArg <= 2u) ? portArg : 2u;
    } else {
        gPortMode = 2u;
    }
    const uint32_t initialPort = (gPortMode == 1u) ? 1u : 0u;
    selectUsbPort(initialPort);

    /* (e) Switch DWC3 to Host mode cleanly and reset xHCI. */
    gUsbHostStep = "dwc3-host";
    uint32_t maxPorts = 0;
    uintptr_t opBase = 0;
    if (!switchDwc3ToHost(&maxPorts, &opBase)) {
        if (strcmp(gUsbHostStep, "dwc3-host") == 0) {
            gUsbHostStep = "dwc3-host-fail";
        }
        printf("BALDUR UsbHost: DWC3 host switch failed\n");
        thread_terminate(current_thread());
        return;
    }

    /* (f) Ensure IOUSBHostFamily / AppleUSBHostResources is loaded (non-fatal). */
    gUsbHostStep = "usb-family";
    ensureUsbHostStackLoaded();

    /* (g) Register BaldurXhciHost, create BaldurUsbHostNub, and attach/start BaldurXhciHost. */
    gUsbHostStep = "xhci-reg";
    if (!baldur_xhcihost_register()) {
        gUsbHostStep = "xhci-reg-fail";
        printf("BALDUR UsbHost: baldur_xhcihost_register failed\n");
        thread_terminate(current_thread());
        return;
    }

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!modHandle) {
        gUsbHostStep = "premod-fail";
        printf("BALDUR UsbHost: BaldurUsbHostNub preModLoad failed\n");
        thread_terminate(current_thread());
        return;
    }
    baldur_usbhost_meta_init();
    const OSReturn postRc = OSMetaClass::postModLoad(modHandle);
    if (postRc != kOSReturnSuccess) {
        gUsbHostStep = "postmod-fail";
        gUsbHostErr = (uint32_t)postRc;
        printf("BALDUR UsbHost: BaldurUsbHostNub postModLoad failed %x\n", postRc);
        thread_terminate(current_thread());
        return;
    }

    BaldurUsbHostNub *nub = OSTypeAlloc(BaldurUsbHostNub);
    IODeviceMemory *range = IODeviceMemory::withRange(kDwc3Phys, kXhciWindowBytes);
    const OSObject *rangeObj = range;
    OSArray *ranges = range ? OSArray::withObjects(&rangeObj, 1u) : nullptr;
    OSData *busNum = OSData::withBytes("\0\0\0\0", 4u);
    bool nubOk = nub && nub->init() && ranges && busNum;
    if (nubOk) {
        nub->setDeviceMemory(ranges);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", busNum);
        nub->setProperty("UsbHostControllerUSB2LPMPolicy", uint64_t(0), 32);
        nubOk = nub->attach(platform);
    }
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(range);
    OSSafeReleaseNULL(busNum);
    if (!nubOk) {
        gUsbHostStep = "nub-fail";
        printf("BALDUR UsbHost: BaldurUsbHostNub init/attach failed\n");
        OSSafeReleaseNULL(nub);
        thread_terminate(current_thread());
        return;
    }

    OSObject *xhciObj = OSMetaClass::allocClassWithName("BaldurXhciHost");
    IOService *xhci = OSDynamicCast(IOService, xhciObj);
    if (!xhci) {
        gUsbHostStep = "xhci-alloc-fail";
        printf("BALDUR UsbHost: allocClassWithName(BaldurXhciHost) failed\n");
        OSSafeReleaseNULL(xhciObj);
        nub->detach(platform);
        nub->release();
        thread_terminate(current_thread());
        return;
    }

    OSDictionary *table = OSDictionary::withCapacity(4);
    if (table) {
        setDictStr(table, "IOClass", "BaldurXhciHost");
        setDictStr(table, "IOProviderClass", "BaldurUsbHostNub");
        setDictStr(table, "CFBundleIdentifier", "com.apple.driver.usb.AppleUSBXHCI");
    }
    const bool initOk = xhci->init(table);
    OSSafeReleaseNULL(table);

    gUsbHostStep = "xhci-start";
    bool started = false;
    if (initOk && xhci->attach(nub)) {
        started = xhci->start(nub);
        if (!started) {
            xhci->detach(nub);
        }
    }
    if (!started) {
        gUsbHostStep = "xhci-start-fail";
        gUsbHostErr = initOk ? 1u : 0u;
        printf("BALDUR UsbHost: BaldurXhciHost init/attach/start failed (init=%u)\n", initOk ? 1u : 0u);
        xhci->release();
        nub->detach(platform);
        nub->release();
        thread_terminate(current_thread());
        return;
    }
    xhci->registerService();
    xhci->release();
    nub->release();
    gUsbHostStep = "active";
    gUsbHostErr = 0u;
    printf("BALDUR UsbHost: BaldurXhciHost started and registered on usb-host0\n");

    /* (h) If baldur-usb-port == 2 (auto), watch root ports and toggle GPIO 30 as needed. */
    if (gPortMode == 2u) {
        runAutoPortWatchLoop(opBase, maxPorts);
    }

    thread_terminate(current_thread());
}

}  // namespace

extern "C" void baldur_usbhost_diag(const char **outStep, uint32_t *outErr,
                                    uint32_t *outPort, uint32_t *outPorts, uint32_t *outPortsc0)
{
    if (outStep) *outStep = gUsbHostStep;
    if (outErr) *outErr = gUsbHostErr;
    if (outPort) *outPort = gActivePort;
    if (outPorts) *outPorts = gUsbHostPorts;
    if (outPortsc0) *outPortsc0 = gUsbHostPortsc0;
}

extern "C" void native_baldur_usbhost_start(void)
{
    uint32_t on = 1u;
    if (PE_parse_boot_argn("baldur-usbhost", &on, sizeof(on)) && on == 0u) {
        return;
    }
    if (__atomic_exchange_n(&gUsbHostStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    gUsbHostMode = on;
    thread_t thread = nullptr;
    if (kernel_thread_start(usbHostWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("BALDUR UsbHost: worker launched\n");
    } else {
        __atomic_store_n(&gUsbHostStarted, 0u, __ATOMIC_RELEASE);
        printf("BALDUR UsbHost: worker launch failed\n");
    }
}
