// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR Adreno 840v2 startup coordinator: reserves the contiguous GPU pool
// synchronously in bsd_init before launchd, runs Levels 1..15 on a dedicated
// kernel thread, publishes NativeAdrenoGpu, and registers deferred AGXAccelerator.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "BaldurA840.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void baldur_a840_accel_meta_init(void) __asm__("__GLOBAL__sub_I_BaldurA840Accel.cpp");
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                      uint32_t *readback, uint64_t *router) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));

namespace {

constexpr uint32_t kA840GicIntid = 332u;  /* SM8850P kgsl_3d0_irq: GIC_SPI 300 (32 + 300), level-high */

uint32_t gStarted = 0;
uint32_t gAccelRegistered = 0;
uint32_t gIrqAttached = 0;
const OSMetaClass *gA840AccelParent = nullptr;

void a840IrqHandler(void *)
{
    if (baldur_a840_irq() != 0 && armcpu_spi_mask) {
        (void)armcpu_spi_mask(kA840GicIntid, true);
    }
}

void a840IrqEnable(void)
{
    if (!armcpu_spi_attach) {
        printf("BALDUR A840: armcpu_spi_attach unavailable; staying on fence poll\n");
        return;
    }
    if (__atomic_exchange_n(&gIrqAttached, 1u, __ATOMIC_ACQ_REL)) {
        if (armcpu_spi_mask) {
            (void)armcpu_spi_mask(kA840GicIntid, false);
        }
        return;
    }
    uint32_t readback = 0;
    uint64_t router = 0;
    const IOReturn rc = armcpu_spi_attach(kA840GicIntid, false, a840IrqHandler, nullptr, &readback, &router);
    printf("BALDUR A840: GIC SPI 300 (INTID %u, level) attach rc=%#x rb=%#x router=%#llx\n",
           kA840GicIntid, (unsigned)rc, readback, (unsigned long long)router);
    if (rc != kIOReturnSuccess) {
        __atomic_store_n(&gIrqAttached, 0u, __ATOMIC_RELEASE);
    }
}

bool registerAccelerator(void)
{
    if (__atomic_load_n(&gAccelRegistered, __ATOMIC_ACQUIRE)) {
        return true;
    }
    IOService *published = baldur_a840_published_service();
    if (!published) {
        printf("BALDUR A840: NativeAdrenoGpu unavailable; skipping AGXAccelerator\n");
        return false;
    }

    const OSSymbol *accName = OSSymbol::withCString("IOAccelerator");
    const OSMetaClass *accMeta = accName ? OSMetaClass::getMetaClassWithName(accName) : nullptr;
    OSReturn gfxLoad = kOSReturnSuccess;
    for (unsigned attempt = 0; !accMeta && attempt < 60; ++attempt) {
        gfxLoad = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        accMeta = accName ? OSMetaClass::getMetaClassWithName(accName) : nullptr;
        if (!accMeta && attempt + 1 < 60) {
            IOSleep(250);
        }
    }
    if (accName) {
        accName->release();
    }
    const uint32_t parentSize = accMeta ? accMeta->getClassSize() : 0u;
    const uint32_t ownSize = baldur_a840_accel_instance_size();
    printf("BALDUR A840: IOAccelerator load=%x meta=%p size=0x%x (own=0x%x)\n",
           gfxLoad, (void *)accMeta, parentSize, ownSize);
    if (!accMeta || parentSize > ownSize) {
        printf("BALDUR A840: IOAccelerator parent unavailable or oversized\n");
        return false;
    }

    gA840AccelParent = accMeta;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("BALDUR A840: AGXAccelerator preModLoad failed\n");
        return false;
    }
    baldur_a840_accel_meta_init();
    OSReturn postRc = OSMetaClass::postModLoad(handle);
    if (postRc != kOSReturnSuccess) {
        printf("BALDUR A840: AGXAccelerator postModLoad failed %x\n", postRc);
        return false;
    }

    IOService *accel = baldur_a840_accel_allocate();
    if (!accel) {
        printf("BALDUR A840: AGXAccelerator alloc failed\n");
        return false;
    }
    const char *step = !accel->init() ? "init" :
                       !accel->attach(published) ? "attach" :
                       !accel->start(published) ? "start" : nullptr;
    if (step) {
        printf("BALDUR A840: AGXAccelerator %s failed\n", step);
        accel->release();
        return false;
    }
    __atomic_store_n(&gAccelRegistered, 1u, __ATOMIC_RELEASE);
    return true;
}

void a840StartThread(void *arg)
{
    const unsigned mode = (unsigned)(uintptr_t)arg;
    uint32_t delaySec = 3u;
    (void)PE_parse_boot_argn("baldur-a840-delay", &delaySec, sizeof(delaySec));
    if (delaySec > 0) {
        if (delaySec > 60u) {
            delaySec = 60u;
        }
        IOSleep(delaySec * 1000u);
    }

    int targetLevel = 15;
    (void)PE_parse_boot_argn("baldur-a840-level", &targetLevel, sizeof(targetLevel));
    if (targetLevel < 1) {
        targetLevel = 1;
    } else if (targetLevel > 15) {
        targetLevel = 15;
    }

    const int ready = baldur_a840_bringup_sync(targetLevel);
    if (ready) {
        if (armcpu_spi_attach) {
            baldur_a840_irq_attach(a840IrqEnable);
        }
        baldur_a840_uc_publish();
        if (mode >= 2u) {
            (void)registerAccelerator();
        }
    } else {
        printf("BALDUR A840: bring-up target level %d did not reach GPU ready\n", targetLevel);
    }
    IOExitThread();
}

}  // namespace

extern "C" const OSMetaClass *native_baldur_a840_accel_parent(void)
{
    if (!gA840AccelParent) {
        panic("BALDUR A840: IOAccelerator parent not resolved before AGXAccelerator metaclass init");
    }
    return gA840AccelParent;
}

extern "C" int baldur_a840_accel_ready(void)
{
    return __atomic_load_n(&gAccelRegistered, __ATOMIC_ACQUIRE) ? 1 : 0;
}

extern "C" void native_baldur_a840_start(void)
{
    unsigned mode = 0;
    PE_parse_boot_argn("baldur-a840", &mode, sizeof(mode));
    if (!mode) {
        return;
    }
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }

    int targetLevel = 15;
    (void)PE_parse_boot_argn("baldur-a840-level", &targetLevel, sizeof(targetLevel));
    if (targetLevel >= 13) {
        baldur_a840_pool_reserve();
    }

    IOThread thr = IOCreateThread(a840StartThread, (void *)(uintptr_t)mode);
    printf("BALDUR A840: async bring-up mode=%u level=%d thread=%p\n",
           mode, targetLevel, (void *)thr);
}
