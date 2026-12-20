// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR (TB323FU / SM8850P) macOS 27.3 OS services bootstrap:
//   - AppleKeyStoreState (aks=1 aks-sls=3)
//   - SoftwareAES (IOAESAccelerator on Oryon ARMv8.2 Crypto Extensions)
//   - Synthetic en0 Ethernet (for IOTimeSyncFamily / clocksyncd / WindowServer)
//   - NativeSoftGpu (Stage 2 CPU Metal accelerator for WindowServer bring-up)
//   - GopDisplay (macOS 27.3 IOMobileFramebufferLegacy 1904x3040 scanout)
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void baldur_aks_meta_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" void baldur_aes_meta_init(void) __asm__("__GLOBAL__sub_I_NativeAES.cpp");
extern "C" void baldur_soft_gpu_meta_init(void) __asm__("__GLOBAL__sub_I_NativeSoftGpu.cpp") __attribute__((weak_import));
extern "C" IOService *native_keyevents_allocate(void);
extern "C" IOService *native_aes_allocate(void);
extern "C" IOService *native_soft_gpu_allocate(void) __attribute__((weak_import));
extern "C" void baldur_ethernet_probe(void) __attribute__((weak_import));
extern "C" void native_baldur_gop_display_start(void) __attribute__((weak_import));
extern "C" volatile uint32_t native_aes_kat_status;
extern "C" volatile uint32_t native_aes_registered;
extern "C" volatile uint32_t native_aes_interface_status;

namespace {
uint32_t gServicesStarted = 0;
uint32_t gSoftGpuRegistered = 0;
const OSMetaClass *gAesParent = nullptr;
const OSMetaClass *gAccelParent = nullptr;

bool startSoftGpu(IOService *resources)
{
    /* M3 has no Adreno hardware driver: the CPU Metal accelerator is the
     * default path.  baldur-soft-gpu=0 turns it off. */
    unsigned softGpuOn = 1;
    PE_parse_boot_argn("baldur-soft-gpu", &softGpuOn, sizeof(softGpuOn));
    if (!softGpuOn || !baldur_soft_gpu_meta_init || !native_soft_gpu_allocate || !resources) {
        return false;
    }
    if (__atomic_load_n(&gSoftGpuRegistered, __ATOMIC_ACQUIRE)) {
        return true;
    }
    const OSSymbol *accName = OSSymbol::withCString("IOAccelerator");
    const OSMetaClass *accMeta = accName ? OSMetaClass::getMetaClassWithName(accName) : nullptr;
    OSReturn gfxLoad = kOSReturnSuccess;
    if (!accMeta) {
        gfxLoad = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        accMeta = accName ? OSMetaClass::getMetaClassWithName(accName) : nullptr;
    }
    if (accName) {
        accName->release();
    }
    printf("BALDUR Services: IOAccelerator load=%x meta=%p size=0x%x\n",
           gfxLoad, accMeta, accMeta ? accMeta->getClassSize() : 0u);
    if (!accMeta) {
        return false;
    }
    gAccelParent = accMeta;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("BALDUR Services: NativeSoftGpu preModLoad failed\n");
        return false;
    }
    baldur_soft_gpu_meta_init();
    OSReturn postRc = OSMetaClass::postModLoad(handle);
    if (postRc != kOSReturnSuccess) {
        printf("BALDUR Services: NativeSoftGpu postModLoad failed %x\n", postRc);
        return false;
    }
    IOService *gpu = native_soft_gpu_allocate();
    if (!gpu) {
        printf("BALDUR Services: NativeSoftGpu alloc failed\n");
        return false;
    }
    if (!gpu->init()) {
        printf("BALDUR Services: NativeSoftGpu init failed\n");
        gpu->release();
        return false;
    }
    gpu->setProperty("IOClass", "NativeSoftAccelerator");
    gpu->setProperty("IOProviderClass", "IOResources");
    gpu->setProperty("IOMatchCategory", "NativeSoftAccelerator");
    gpu->setProperty("MetalPluginName", "NativeSoftMetal");
    gpu->setProperty("MetalPluginClassName", "NativeSoftMetalDevice");
    const char *step = !gpu->attach(resources) ? "attach" :
                       !gpu->start(resources) ? "start" : nullptr;
    printf("BALDUR Services: NativeSoftGpu %s\n", step ? step : "started");
    if (step) {
        gpu->release();
        return false;
    }
    __atomic_store_n(&gSoftGpuRegistered, 1u, __ATOMIC_RELEASE);
    return true;
}

void gopDisplayStartThread(void *)
{
    /* Wait briefly for bsd_init / root mount / IOKit matching before probing IOSurfaceRoot. */
    IOSleep(3000);
    if (!__atomic_load_n(&gSoftGpuRegistered, __ATOMIC_ACQUIRE)) {
        OSDictionary *matching = IOService::serviceMatching("IOResources");
        IOService *resources = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
        if (matching) {
            matching->release();
        }
        if (resources) {
            startSoftGpu(resources);
            resources->release();
        }
    }
    if (native_baldur_gop_display_start) {
        native_baldur_gop_display_start();
    }
    IOExitThread();
}
}

extern "C" const OSMetaClass *native_baldur_aes_parent(void)
{
    if (!gAesParent) {
        panic("BALDUR Services: IOAESAccelerator parent not resolved before NativeAES metaclass init");
    }
    return gAesParent;
}

extern "C" const OSMetaClass *native_baldur_accel_parent(void)
{
    if (!gAccelParent) {
        panic("BALDUR Services: IOAccelerator parent not resolved before NativeSoftGpu metaclass init");
    }
    return gAccelParent;
}

extern "C" void native_baldur_services_start(void)
{
    if (__atomic_exchange_n(&gServicesStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }

    /* 1. Load IOCryptoAcceleratorFamily so IOAESAccelerator metaclass is live. */
    OSReturn aesLoad = OSKextLoadKextWithIdentifier("com.apple.iokit.IOCryptoAcceleratorFamily");
    const OSSymbol *aesName = OSSymbol::withCString("IOAESAccelerator");
    const OSMetaClass *aesMeta = aesName ? OSMetaClass::getMetaClassWithName(aesName) : nullptr;
    if (aesName) {
        aesName->release();
    }
    uint32_t aesSize = aesMeta ? aesMeta->getClassSize() : 0u;
    printf("BALDUR Services: IOAESAccelerator load=%x meta=%p size=0x%x\n",
           aesLoad, aesMeta, aesSize);
    bool aesParentOk = (aesMeta != nullptr && aesSize == 0x120u);
    if (aesParentOk) {
        gAesParent = aesMeta;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("BALDUR Services: preModLoad failed\n");
        return;
    }
    baldur_aks_meta_init();
    if (aesParentOk) {
        baldur_aes_meta_init();
    }
    OSReturn status = OSMetaClass::postModLoad(handle);
    if (status != kOSReturnSuccess) {
        printf("BALDUR Services: postModLoad failed %x\n", status);
        return;
    }

    OSDictionary *matching = IOService::serviceMatching("IOResources");
    IOService *resources = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    if (matching) {
        matching->release();
    }
    if (!resources) {
        printf("BALDUR Services: IOResources unavailable\n");
        return;
    }

    if (IOService *aks = native_keyevents_allocate()) {
        const char *step = !aks->init() ? "init" : !aks->attach(resources) ? "attach" :
                           !aks->start(resources) ? "start" : nullptr;
        printf("BALDUR Services: AppleKeyStore %s\n", step ? step : "started");
    }

    if (aesParentOk) {
        if (IOService *aes = native_aes_allocate()) {
            const char *step = !aes->init() ? "init" : !aes->attach(resources) ? "attach" :
                               !aes->start(resources) ? "start" : nullptr;
            printf("BALDUR Services: SoftwareAES %s kat=%u reg=%u iface=%u\n",
                   step ? step : "started",
                   native_aes_kat_status, native_aes_registered, native_aes_interface_status);
        }
    }

    (void)startSoftGpu(resources);

    if (baldur_ethernet_probe) {
        baldur_ethernet_probe();
    }

    if (native_baldur_gop_display_start) {
        IOThread thr = IOCreateThread(gopDisplayStartThread, nullptr);
        printf("BALDUR Services: GopDisplay async thread=%p\n", (void *)thr);
    }
}

/* ---- macOS 27.3 OS profile symbol contract ---------------------------------
 * native_exit_trace: exit() trace hook (macos-droidvm-k27-parity), defined
 * strongly here so arm64e ld64 -fixup_chains binds it statically with zero
 * chained-fixup imports.
 * (native_gpu_addon_stage is defined in bsd/kern/kern_exec.c when
 *  CONFIG_XNU_OWNER_DATA_MOUNT=y via zzy-native-gpu-addon-mount.patch;
 *  native_gpu_addon_release is static in kern_exec.c.)
 */
extern "C" void native_exit_trace(int pid, const char *name, int status)
{
    if (!name) {
        return;
    }
    if (status != 0 || strcmp(name, "WindowServer") == 0 ||
        strcmp(name, "loginwindow") == 0 || strcmp(name, "launchd") == 0) {
        printf("BALDUR EXIT: pid=%d proc=%s status=0x%x\n", pid, name, (unsigned)status);
    }
}
