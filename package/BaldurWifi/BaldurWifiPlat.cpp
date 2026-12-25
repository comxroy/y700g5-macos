// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS 27.3 IOKit MMIO & physically-contiguous Write-Combine DMA helpers for BaldurWifi (WCN7860).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/task.h>
#include <libkern/c++/OSData.h>
#include <libkern/libkern.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>
#include <stdint.h>
#include <string.h>

#include "BaldurWifi.h"

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);

namespace {

inline void cacheCleanInvalidate(uintptr_t va, size_t bytes)
{
    uintptr_t p = va & ~uintptr_t(63u);
    const uintptr_t end = va + bytes;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

}  // namespace

extern "C" uintptr_t baldur_wifi_map_io(uint64_t pa, size_t bytes)
{
    if (!bytes) {
        return 0;
    }
    const uint64_t basePa = pa & ~UINT64_C(4095);
    const uint64_t lead = pa - basePa;
    const size_t mapBytes = (size_t)((bytes + lead + 4095ull) & ~UINT64_C(4095));
    const vm_offset_t va = ml_io_map_unmappable(static_cast<vm_offset_t>(basePa),
                                                static_cast<vm_size_t>(mapBytes),
                                                VM_WIMG_IO);
    return va ? static_cast<uintptr_t>(va + lead) : 0;
}

extern "C" uintptr_t baldur_wifi_alloc_dma(size_t bytes, uint64_t *pa_out, int write_combine)
{
    if (!bytes || !pa_out) {
        return 0;
    }
    const uint64_t allocBytes = (static_cast<uint64_t>(bytes) + 4095ull) & ~UINT64_C(4095);
    if (allocBytes == 0 || allocBytes >= ((UINT64_C(2) << 30) - 4096ull)) {
        return 0;
    }
    const uint64_t limit = UINT64_C(1) << 36;
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryMapperNone) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        static_cast<mach_vm_size_t>(allocBytes),
        (limit - 1ull) & ~UINT64_C(4095));
    if (!desc) {
        return 0;
    }
    if (desc->prepare() != kIOReturnSuccess) {
        desc->release();
        return 0;
    }
    IOByteCount segLen = 0, tailLen = 0;
    const addr64_t first = desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    const addr64_t last = desc->getPhysicalSegment(static_cast<IOByteCount>(allocBytes - 4096ull),
                                                   &tailLen, kIOMemoryMapperNone);
    void *virt = desc->getBytesNoCopy();
    if (!first || (first & 4095ull) || !virt || (reinterpret_cast<uintptr_t>(virt) & 4095ull) ||
        last != first + allocBytes - 4096ull || first >= limit || allocBytes > limit - first ||
        desc->getLength() != allocBytes) {
        (void)desc->complete();
        desc->release();
        return 0;
    }

    bzero(virt, static_cast<size_t>(allocBytes));
    cacheCleanInvalidate(reinterpret_cast<uintptr_t>(virt), static_cast<size_t>(allocBytes));
    *pa_out = static_cast<uint64_t>(first);

    if (write_combine) {
        const vm_offset_t wcVa = ml_io_map_unmappable(static_cast<vm_offset_t>(first),
                                                      static_cast<vm_size_t>(allocBytes),
                                                      VM_WIMG_WCOMB);
        if (!wcVa) {
            (void)desc->complete();
            desc->release();
            *pa_out = 0;
            return 0;
        }
        /* Descriptor stays permanently retained for the lifetime of the Wi-Fi driver. */
        return static_cast<uintptr_t>(wcVa);
    }

    return reinterpret_cast<uintptr_t>(virt);
}

extern "C" void baldur_wifi_clean_dcache(uintptr_t va, size_t bytes)
{
    uintptr_t p = va & ~uintptr_t(63u);
    const uintptr_t end = va + bytes;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" void baldur_wifi_get_board_mac(unsigned char out[6])
{
    char macStr[32] = {};
    if (PE_parse_boot_arg_str("baldur-wifi-mac", macStr, sizeof(macStr))) {
        unsigned b[6] = {};
        unsigned idx = 0;
        const char *p = macStr;
        while (*p && idx < 6u) {
            unsigned v = 0, digits = 0;
            while (*p && *p != ':' && digits < 2u) {
                const char c = *p++;
                const unsigned d = (c >= '0' && c <= '9') ? (unsigned)(c - '0') :
                                   (c >= 'a' && c <= 'f') ? (unsigned)(c - 'a' + 10) :
                                   (c >= 'A' && c <= 'F') ? (unsigned)(c - 'A' + 10) : 99u;
                if (d >= 16u) break;
                v = (v << 4) | d;
                ++digits;
            }
            if (digits == 0u) break;
            b[idx++] = v;
            if (*p == ':') ++p;
        }
        if (idx == 6u && !(b[0] & 1u)) {
            for (unsigned i = 0; i < 6u; ++i) {
                out[i] = static_cast<unsigned char>(b[i]);
            }
            return;
        }
    }

    uint64_t seed = 0x5442333233467860ull;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) {
            memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
        }
        chosen->release();
    }
    /* Locally-administered unicast MAC distinct from BaldurEthernet's en0 MAC. */
    out[0] = 0x02u;
    out[1] = 0x54u;
    out[2] = static_cast<unsigned char>((seed >> 24) & 0xffu);
    out[3] = static_cast<unsigned char>((seed >> 16) & 0xffu);
    out[4] = static_cast<unsigned char>((seed >> 8) & 0xffu);
    out[5] = static_cast<unsigned char>((seed ^ 0x78u) & 0xffu);
}
