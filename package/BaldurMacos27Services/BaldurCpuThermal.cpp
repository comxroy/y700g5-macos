// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR (TB323FU / SM8850P) SCMI CPUFreq Governor + TSENS Thermal Protection + Input Boost.
//
// Hardware-verified against TB323FU stock vendor_boot_a.img FDT & baldur-skin-thermal.dtsi:
//   - qcom,pdp0@0x19980000  SCMI mailbox TX doorbell (domain 0: cores 0..5, 28 OPPs 384..3628.8 MHz)
//   - qcom,pdp1@0x1a980000  SCMI mailbox TX doorbell (domain 1: cores 6..7, 27 OPPs 768..4396.8 MHz)
//   - pdp-sram@0x81f08000   SCMI shared memory (rx +0x000, tx +0x100, protocol 0x13)
//   - tsens1@0x0c22a000     Cluster 0 junction sensors (0..11)
//   - tsens3@0x0c22c000     Cluster 1 junction sensors (0..3)
//   - tsens5@0x0c22e000     GPU (0..10) + DDR (11) junction sensors
//
// Boot-arg `baldur-cpufreq`:
//   0 = disabled
//   1 = read-only SCMI/TSENS probe only
//   2 = (default) dynamic idle/boost governor + TSENS hardware thermal throttling
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" int baldur_gop_is_soft_blank(void) __attribute__((weak_import));

namespace {

constexpr uint64_t kPdp0MboxPa = 0x19980000ull;
constexpr uint64_t kPdp1MboxPa = 0x1a980000ull;
constexpr uint64_t kPdpShmemPa = 0x81f08000ull;
constexpr uint32_t kPdpShmemTx = 0x100u;
constexpr uint32_t kPdpShmemBytes = 0x80u;
constexpr uint32_t kScmiProtoPerf = 0x13u;
constexpr uint32_t kScmiFree = 1u << 0;
constexpr uint32_t kScmiErr = 1u << 1;
constexpr uint64_t kCpuIoUpperPa = 0x8c0000000ull;

constexpr uint64_t kTsens1Pa = 0x0c22a000ull;
constexpr uint64_t kTsens3Pa = 0x0c22c000ull;
constexpr uint64_t kTsens5Pa = 0x0c22e000ull;

// SM8850P (kaanapali / baldur) verified OPP tables in kHz.
constexpr uint32_t kOppDom0[] = {
    384000,  537600,  691200,  787200,  883200,  998400,  1113600, 1228800, 1324800, 1440000,
    1555200, 1670400, 1785600, 1900800, 1996800, 2112000, 2227200, 2361600, 2496000, 2611200,
    2745600, 2899200, 3033600, 3187200, 3302400, 3398400, 3513600, 3628800,
};
constexpr uint32_t kOppDom1[] = {
    768000,  883200,  1017600, 1132800, 1267200, 1382400, 1497600, 1632000, 1747200, 1862400,
    1977600, 2112000, 2227200, 2438400, 2668800, 2880000, 3129600, 3398400, 3648000, 3763200,
    3859200, 3974400, 4070400, 4185600, 4262400, 4339200, 4396800,
};
constexpr uint32_t kDom0Top = static_cast<uint32_t>(sizeof(kOppDom0) / sizeof(kOppDom0[0]) - 1u);
constexpr uint32_t kDom1Top = static_cast<uint32_t>(sizeof(kOppDom1) / sizeof(kOppDom1[0]) - 1u);

// Thermal trip points in deci-Celsius (0.1 C) with generous hysteresis so the
// governor glides smoothly instead of oscillating under burst UI launches.
constexpr int32_t kTrip1On  = 830;   // 83.0 C: gentle comfort cap
constexpr int32_t kTrip1Off = 730;
constexpr int32_t kTrip2On  = 890;   // 89.0 C: strong throttle
constexpr int32_t kTrip2Off = 790;
constexpr int32_t kTrip3On  = 950;   // 95.0 C: emergency minimum OPP
constexpr int32_t kTrip3Off = 850;
constexpr uint64_t kThermStepDownDwellNs = 2500000000ull;  // 2.5 s per step-down

struct CpuDomain {
    const uint32_t *khz;
    uint32_t top;
    volatile uint32_t level;
    int method;  // -1 unavailable, 0 mailbox, 1 mailbox+pdp1db, 2 fastchannel
    vm_offset_t fast;
    vm_offset_t fastDb;
    uint64_t fastDbSet;
    uint64_t fastDbKeep;
    uint32_t changes;
    uint32_t errors;
};

CpuDomain gDom[2] = {
    {kOppDom0, kDom0Top, kDom0Top, -1, 0, 0, 0, 0, 0, 0},
    {kOppDom1, kDom1Top, kDom1Top, -1, 0, 0, 0, 0, 0, 0},
};

vm_offset_t gMbox0 = 0, gMbox1 = 0, gShmem = 0;
vm_offset_t gTsens[3] = {0, 0, 0};
uint32_t gScmiToken = 0;
uint32_t gScmiVer = 0;
uint32_t gScmiDomains = 0;
uint32_t gMode = 0;
volatile uint32_t gStarted = 0;
volatile uint32_t gReady = 0;
volatile uint32_t gThermLevel = 0;
volatile int32_t gLastTemp[3] = {-9999, -9999, -9999};
volatile uint64_t gBoostUntilNs = 0;
volatile uint64_t gLastInputNs = 0;
volatile uint64_t gBoostCount = 0;

inline uint32_t mmRd(vm_offset_t base, uint32_t off)
{
    const uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

inline void mmWr(vm_offset_t base, uint32_t off, uint32_t v)
{
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
}

inline uint64_t nowNs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

int32_t readTsensMaxDeciC(unsigned idx, unsigned count)
{
    if (!gTsens[idx]) {
        return -9999;
    }
    int32_t best = -9999;
    for (unsigned s = 0; s < count; ++s) {
        const uint32_t v = mmRd(gTsens[idx], 0xa0u + s * 4u);
        if ((v & (1u << 21)) == 0u) {
            continue;
        }
        const int32_t t = static_cast<int32_t>(v << 20) >> 20;
        if (t > best) {
            best = t;
        }
    }
    return best;
}

int scmiCall(uint32_t msg, const uint32_t *in, uint32_t nin,
             uint32_t *out, uint32_t maxOut, uint32_t *nOut)
{
    const vm_offset_t sh = gShmem + kPdpShmemTx;
    *nOut = 0u;
    uint64_t deadline = 0;
    clock_interval_to_deadline(30, NSEC_PER_MSEC, &deadline);
    while ((mmRd(sh, 0x4u) & kScmiFree) == 0u) {
        if (mach_absolute_time() > deadline) {
            return -1;
        }
    }
    const uint32_t tok = (++gScmiToken) & 0x3ffu;
    mmWr(sh, 0x4u, 0u);
    mmWr(sh, 0x10u, 0u);
    mmWr(sh, 0x14u, 4u + nin * 4u);
    mmWr(sh, 0x18u, (msg & 0xffu) | ((kScmiProtoPerf & 0xffu) << 10) | (tok << 18));
    for (uint32_t i = 0; i < nin; ++i) {
        mmWr(sh, 0x1cu + i * 4u, in[i]);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    mmWr(gMbox0, 0x104u, tok | 1u);

    clock_interval_to_deadline(50, NSEC_PER_MSEC, &deadline);
    for (;;) {
        const uint32_t st = mmRd(sh, 0x4u);
        if ((st & (kScmiFree | kScmiErr)) && ((mmRd(sh, 0x18u) >> 18) & 0x3ffu) == tok) {
            if (st & kScmiErr) {
                return -3;
            }
            break;
        }
        if (mach_absolute_time() > deadline) {
            return -2;
        }
    }
    const uint32_t len = mmRd(sh, 0x14u);
    uint32_t words = len >= 4u ? (len - 4u) / 4u : 0u;
    const uint32_t maxWords = (kPdpShmemBytes - 0x1cu) / 4u;
    if (words > maxWords) {
        words = maxWords;
    }
    for (uint32_t i = 0; i < words && i < maxOut; ++i) {
        out[i] = mmRd(sh, 0x1cu + i * 4u);
    }
    *nOut = words < maxOut ? words : maxOut;
    return 0;
}

uint32_t scmiGetLevel(uint32_t d)
{
    uint32_t in[1] = {d};
    uint32_t out[8] = {};
    uint32_t n = 0;
    if (scmiCall(0x8u, in, 1u, out, 8u, &n) == 0 && n > 1u && static_cast<int32_t>(out[0]) == 0) {
        return out[1];
    }
    return ~0u;
}

int scmiSetLevelVia(uint32_t d, uint32_t level, int method)
{
    CpuDomain &dm = gDom[d];
    if (level > dm.top) {
        level = dm.top;
    }
    if (method == 2) {
        if (!dm.fast) {
            return -5;
        }
        *reinterpret_cast<volatile uint32_t *>(dm.fast) = level;
        __asm__ volatile("dsb sy" ::: "memory");
        if (dm.fastDb) {
            const uint32_t keep = *reinterpret_cast<volatile uint32_t *>(dm.fastDb) &
                                  static_cast<uint32_t>(dm.fastDbKeep);
            *reinterpret_cast<volatile uint32_t *>(dm.fastDb) =
                keep | static_cast<uint32_t>(dm.fastDbSet);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        return 0;
    }
    uint32_t in[2] = {d, level};
    uint32_t out[4] = {};
    uint32_t n = 0;
    const int r = scmiCall(0x7u, in, 2u, out, 4u, &n);
    if (!r && method == 1 && gMbox1) {
        mmWr(gMbox1, 0x104u, 1u);
    }
    return r ? r : (n ? static_cast<int>(out[0]) : -4);
}

void probeFastChannel(uint32_t d)
{
    CpuDomain &dm = gDom[d];
    uint32_t in[2] = {d, 0x7u};
    uint32_t out[16] = {};
    uint32_t n = 0;
    const int r = scmiCall(0xbu, in, 2u, out, 16u, &n);
    if (r || n < 6u || out[0] != 0u) {
        return;
    }
    const uint64_t chan = (static_cast<uint64_t>(out[4]) << 32) | out[3];
    const uint64_t db = n > 7u ? ((static_cast<uint64_t>(out[7]) << 32) | out[6]) : 0ull;
    if (chan && chan < kCpuIoUpperPa && out[5] >= 4u) {
        const vm_offset_t page = ml_io_map(static_cast<vm_offset_t>(chan & ~0xfffull), 0x1000u);
        dm.fast = page ? (page + static_cast<vm_offset_t>(chan & 0xfffu)) : 0;
    }
    if (db && db < kCpuIoUpperPa && (out[1] & 1u)) {
        const vm_offset_t page = ml_io_map(static_cast<vm_offset_t>(db & ~0xfffull), 0x1000u);
        dm.fastDb = page ? (page + static_cast<vm_offset_t>(db & 0xfffu)) : 0;
        dm.fastDbSet = n > 9u ? ((static_cast<uint64_t>(out[9]) << 32) | out[8]) : 1ull;
        dm.fastDbKeep = n > 11u ? ((static_cast<uint64_t>(out[11]) << 32) | out[10]) : 0ull;
    }
    printf("BALDUR CpuThermal: d%u fast=0x%llx(%u) db=0x%llx(%u)\n",
           d, (unsigned long long)chan, dm.fast ? 1u : 0u,
           (unsigned long long)db, dm.fastDb ? 1u : 0u);
}

bool tryMethod(uint32_t d, uint32_t level, int method)
{
    if (scmiSetLevelVia(d, level, method) != 0) {
        return false;
    }
    IOSleep(15);
    return scmiGetLevel(d) == level;
}

void setDomainLevel(uint32_t d, uint32_t target)
{
    CpuDomain &dm = gDom[d];
    if (dm.method < 0) {
        return;
    }
    if (target > dm.top) {
        target = dm.top;
    }
    if (target == dm.level) {
        return;
    }
    if (scmiSetLevelVia(d, target, dm.method) == 0) {
        dm.level = target;
        ++dm.changes;
    } else {
        ++dm.errors;
    }
}

void cpuThermalWorker(void *, wait_result_t)
{
    // Let early boot finish at ABL's fast default clock before engaging idle scaling.
    IOSleep(4000);

    gTsens[0] = ml_io_map(static_cast<vm_offset_t>(kTsens1Pa), 0x1000u);
    gTsens[1] = ml_io_map(static_cast<vm_offset_t>(kTsens3Pa), 0x1000u);
    gTsens[2] = ml_io_map(static_cast<vm_offset_t>(kTsens5Pa), 0x1000u);

    gMbox0 = ml_io_map(static_cast<vm_offset_t>(kPdp0MboxPa), 0x1000u);
    gMbox1 = ml_io_map(static_cast<vm_offset_t>(kPdp1MboxPa), 0x1000u);
    gShmem = ml_io_map(static_cast<vm_offset_t>(kPdpShmemPa), 0x1000u);
    if (!gMbox0 || !gShmem) {
        printf("BALDUR CpuThermal: SCMI MMIO map failed\n");
        return;
    }

    uint32_t out[16] = {};
    uint32_t n = 0;
    int r = scmiCall(0x0u, nullptr, 0u, out, 16u, &n);
    if (r || n < 2u) {
        printf("BALDUR CpuThermal: SCMI version probe failed r=%d n=%u\n", r, n);
        return;
    }
    gScmiVer = out[1];
    r = scmiCall(0x1u, nullptr, 0u, out, 16u, &n);
    gScmiDomains = (!r && n >= 2u) ? (out[1] & 0xffffu) : 0u;
    const uint32_t init0 = scmiGetLevel(0u);
    const uint32_t init1 = scmiGetLevel(1u);
    printf("BALDUR CpuThermal: SCMI ver=%#x domains=%u init_lvl=%u/%u mode=%u\n",
           gScmiVer, gScmiDomains, init0, init1, gMode);
    if (gScmiDomains < 2u) {
        return;
    }

    if (init0 <= kDom0Top) gDom[0].level = init0;
    if (init1 <= kDom1Top) gDom[1].level = init1;

    if (gMode == 1u) {
        __atomic_store_n(&gReady, 1u, __ATOMIC_RELEASE);
        return;
    }

    probeFastChannel(0u);
    probeFastChannel(1u);

    for (uint32_t d = 0; d < 2u; ++d) {
        const uint32_t probeLvl = (d == 0u) ? 14u : 12u;
        if (gDom[d].fast && tryMethod(d, probeLvl, 2)) {
            gDom[d].method = 2;
        } else if (tryMethod(d, probeLvl, 0)) {
            gDom[d].method = 0;
        } else if (d == 1u && gMbox1 && tryMethod(d, probeLvl, 1)) {
            gDom[d].method = 1;
        }
        if (gDom[d].method >= 0) {
            gDom[d].level = probeLvl;
        }
    }

    printf("BALDUR CpuThermal: active methods=%d/%d (2=fastchan 0=mbox)\n",
           gDom[0].method, gDom[1].method);
    __atomic_store_n(&gReady, 1u, __ATOMIC_RELEASE);

    // Hold balanced boot boost for first 15s (2.50 / 2.88 GHz) so launchd/WindowServer
    // come up briskly without thermal-spiking the SM8850P prime cores.
    const uint64_t bootUntil = nowNs() + 15000000000ull;
    __atomic_store_n(&gLastInputNs, nowNs(), __ATOMIC_RELEASE);

    uint32_t thermLvl = 0u;
    uint64_t lastThermUpNs = 0u;
    uint64_t lastThermDownNs = 0u;
    unsigned tick = 0u;

    for (;;) {
        const uint64_t now = nowNs();

        // Sample TSENS every 500 ms (5 ticks x 100 ms).
        if ((tick % 5u) == 0u) {
            const int32_t t0 = readTsensMaxDeciC(0u, 12u);
            const int32_t t1 = readTsensMaxDeciC(1u, 4u);
            const int32_t t2 = readTsensMaxDeciC(2u, 12u);
            __atomic_store_n(&gLastTemp[0], t0, __ATOMIC_RELAXED);
            __atomic_store_n(&gLastTemp[1], t1, __ATOMIC_RELAXED);
            __atomic_store_n(&gLastTemp[2], t2, __ATOMIC_RELAXED);

            int32_t maxT = t0;
            if (t1 > maxT) maxT = t1;
            if (t2 > maxT) maxT = t2;

            uint32_t nextTherm = thermLvl;
            // Step UP immediately when a higher trip threshold is crossed.
            if (maxT >= kTrip3On) {
                nextTherm = 3u;
            } else if (maxT >= kTrip2On && nextTherm < 2u) {
                nextTherm = 2u;
            } else if (maxT >= kTrip1On && nextTherm < 1u) {
                nextTherm = 1u;
            } else if (maxT > -9000 && nextTherm > 0u) {
                // Step DOWN at most ONE level per dwell interval to prevent 64<->105C oscillation.
                const uint64_t sinceUp = (now > lastThermUpNs) ? (now - lastThermUpNs) : 0u;
                const uint64_t sinceDn = (now > lastThermDownNs) ? (now - lastThermDownNs) : 0u;
                if (sinceUp >= kThermStepDownDwellNs && sinceDn >= kThermStepDownDwellNs) {
                    if (nextTherm == 3u && maxT < kTrip3Off) {
                        nextTherm = 2u;
                    } else if (nextTherm == 2u && maxT < kTrip2Off) {
                        nextTherm = 1u;
                    } else if (nextTherm == 1u && maxT < kTrip1Off) {
                        nextTherm = 0u;
                    }
                }
            }
            if (nextTherm != thermLvl) {
                if (nextTherm > thermLvl) {
                    lastThermUpNs = now;
                } else {
                    lastThermDownNs = now;
                }
                thermLvl = nextTherm;
                __atomic_store_n(&gThermLevel, thermLvl, __ATOMIC_RELEASE);
                printf("BALDUR CpuThermal: thermal level -> %u (cpuE=%d.%dC cpuP=%d.%dC gpu=%d.%dC)\n",
                       thermLvl, t0 / 10, (t0 < 0 ? -t0 : t0) % 10,
                       t1 / 10, (t1 < 0 ? -t1 : t1) % 10,
                       t2 / 10, (t2 < 0 ? -t2 : t2) % 10);
            }
        }

        // Compute target OPP for E-cluster (d0) and P-cluster (d1).
        const bool softBlank = (baldur_gop_is_soft_blank != nullptr) && (baldur_gop_is_soft_blank() != 0);
        const uint64_t boostUntil = __atomic_load_n(&gBoostUntilNs, __ATOMIC_ACQUIRE);
        const uint64_t lastInput = __atomic_load_n(&gLastInputNs, __ATOMIC_ACQUIRE);

        uint32_t want0 = 12u;  // 1.79 GHz balanced cruise
        uint32_t want1 = 10u;  // 1.98 GHz balanced cruise
        if (softBlank) {
            want0 = 2u;   // 691 MHz deep idle
            want1 = 1u;   // 883 MHz deep idle
        } else if (now < boostUntil) {
            want0 = 22u;  // 3.03 GHz snappy interactive burst
            want1 = 19u;  // 3.76 GHz snappy interactive burst
        } else if (now < bootUntil) {
            want0 = 18u;  // 2.50 GHz cool boot burst
            want1 = 15u;  // 2.88 GHz cool boot burst
        } else if (now > lastInput && (now - lastInput) > 8000000000ull) {
            want0 = 6u;   // 1.11 GHz cool idle
            want1 = 4u;   // 1.27 GHz cool idle
        } else if (now > lastInput && (now - lastInput) > 3000000000ull) {
            want0 = 12u;  // 1.79 GHz light cruise
            want1 = 10u;  // 1.98 GHz light cruise
        }

        // Apply TSENS hardware thermal ceiling (always takes priority).
        uint32_t cap0 = kDom0Top;
        uint32_t cap1 = kDom1Top;
        if (thermLvl == 1u) {
            cap0 = 15u;  // 2.11 GHz
            cap1 = 12u;  // 2.23 GHz
        } else if (thermLvl == 2u) {
            cap0 = 10u;  // 1.56 GHz
            cap1 = 8u;   // 1.75 GHz
        } else if (thermLvl >= 3u) {
            cap0 = 2u;   // 691 MHz
            cap1 = 1u;   // 883 MHz
        }
        if (want0 > cap0) want0 = cap0;
        if (want1 > cap1) want1 = cap1;

        setDomainLevel(0u, want0);
        setDomainLevel(1u, want1);

        ++tick;
        IOSleep(100);
    }
}

}  // namespace

extern "C" void baldur_cpu_input_boost(void)
{
    if (!__atomic_load_n(&gReady, __ATOMIC_ACQUIRE) || gMode != 2u) {
        return;
    }
    const uint64_t now = nowNs();
    const uint64_t until = now + 2500000000ull;  // 2.5 s touch/key interactive boost
    __atomic_store_n(&gLastInputNs, now, __ATOMIC_RELEASE);
    const uint64_t cur = __atomic_load_n(&gBoostUntilNs, __ATOMIC_RELAXED);
    if (until > cur) {
        __atomic_store_n(&gBoostUntilNs, until, __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&gBoostCount, 1ull, __ATOMIC_RELAXED);

    /* Zero-latency hardware SCMI fastchannel boost (< 1 us) so touch/gesture
     * starts never wait up to 100 ms at idle frequency for the next governor tick. */
    const uint32_t thermLvl = __atomic_load_n(&gThermLevel, __ATOMIC_ACQUIRE);
    const uint32_t want[2] = {
        thermLvl == 0u ? 22u : (thermLvl == 1u ? 15u : (thermLvl == 2u ? 10u : 2u)),
        thermLvl == 0u ? 19u : (thermLvl == 1u ? 12u : (thermLvl == 2u ? 8u : 1u)),
    };
    for (uint32_t d = 0; d < 2u; ++d) {
        if (gDom[d].method == 2 && gDom[d].fast && gDom[d].level < want[d]) {
            if (scmiSetLevelVia(d, want[d], 2) == 0) {
                gDom[d].level = want[d];
                ++gDom[d].changes;
            }
        }
    }
}

extern "C" void baldur_cpu_diag(uint32_t *out_mode, uint32_t *out_ready,
                                int32_t *out_m0, int32_t *out_m1,
                                uint32_t *out_mhz0, uint32_t *out_mhz1,
                                uint32_t *out_therm, uint64_t *out_boosts,
                                uint32_t *out_changes)
{
    if (out_mode) *out_mode = gMode;
    if (out_ready) *out_ready = __atomic_load_n(&gReady, __ATOMIC_ACQUIRE);
    if (out_m0) *out_m0 = gDom[0].method;
    if (out_m1) *out_m1 = gDom[1].method;
    if (out_mhz0) *out_mhz0 = gDom[0].khz[gDom[0].level] / 1000u;
    if (out_mhz1) *out_mhz1 = gDom[1].khz[gDom[1].level] / 1000u;
    if (out_therm) *out_therm = __atomic_load_n(&gThermLevel, __ATOMIC_ACQUIRE);
    if (out_boosts) *out_boosts = __atomic_load_n(&gBoostCount, __ATOMIC_RELAXED);
    if (out_changes) *out_changes = gDom[0].changes + gDom[1].changes;
}

extern "C" void baldur_cpu_temps(int32_t *out_e, int32_t *out_p, int32_t *out_g, uint32_t *out_therm)
{
    if (out_e) *out_e = __atomic_load_n(&gLastTemp[0], __ATOMIC_RELAXED);
    if (out_p) *out_p = __atomic_load_n(&gLastTemp[1], __ATOMIC_RELAXED);
    if (out_g) *out_g = __atomic_load_n(&gLastTemp[2], __ATOMIC_RELAXED);
    if (out_therm) *out_therm = __atomic_load_n(&gThermLevel, __ATOMIC_ACQUIRE);
}

extern "C" void native_baldur_cpu_thermal_start(void)
{
    uint32_t mode = 2u;
    if (!PE_parse_boot_argn("baldur-cpufreq", &mode, sizeof(mode))) {
        mode = 2u;
    }
    if (mode == 0u) {
        printf("BALDUR CpuThermal: disabled via baldur-cpufreq=0\n");
        return;
    }
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    gMode = mode;
    thread_t thread = nullptr;
    if (kernel_thread_start(cpuThermalWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("BALDUR CpuThermal: worker launched (baldur-cpufreq=%u)\n", mode);
    }
}
