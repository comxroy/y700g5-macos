// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeSoftGpu: deferred IOAccelerator subclass advertising MetalPluginName="NativeSoftMetal"
// so macOS 27.3 WindowServer composites via software CompositorSW onto GopDisplay in Stage 2
// before the hardware GPU Metal path is enabled.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" void proc_selfname(char *, int);
extern "C" const OSMetaClass *native_baldur_accel_parent(void);
extern "C" volatile uint32_t baldur_soft_gpu_prop_reads;
volatile uint32_t baldur_soft_gpu_prop_reads = 0;

class NativeSoftAccelerator : public IOService {
    OSDeclareDefaultStructors(NativeSoftAccelerator)
private:
    uint8_t accelPad[0x100];
public:
    bool start(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    OSObject *copyProperty(const OSSymbol *key) const override;
    OSObject *copyProperty(const OSString *key) const override;
    OSObject *copyProperty(const char *key) const override;
};

NativeSoftAccelerator::MetaClass NativeSoftAccelerator::gMetaClass;
const OSMetaClass * const NativeSoftAccelerator::metaClass = &NativeSoftAccelerator::gMetaClass;
const OSMetaClass * const NativeSoftAccelerator::superClass = &IOService::gMetaClass;
NativeSoftAccelerator::NativeSoftAccelerator(const OSMetaClass *meta) : IOService(meta)
{
    memset(accelPad, 0, sizeof(accelPad));
}
NativeSoftAccelerator::~NativeSoftAccelerator() {}
const OSMetaClass *NativeSoftAccelerator::getMetaClass() const { return &gMetaClass; }
NativeSoftAccelerator::MetaClass::MetaClass()
    : OSMetaClass("NativeSoftAccelerator", native_baldur_accel_parent(), sizeof(NativeSoftAccelerator)) {}
OSDefineBasicStructors(NativeSoftAccelerator, IOService)
OSDefineOperatorMethods(NativeSoftAccelerator)

extern "C" IOService *native_soft_gpu_allocate(void)
{
    return OSTypeAlloc(NativeSoftAccelerator);
}

bool NativeSoftAccelerator::start(IOService *provider)
{
    if (!provider || !IOService::start(provider)) {
        return false;
    }
    setProperty("IOClass", "NativeSoftAccelerator");
    setProperty("IOProviderClass", "IOResources");
    setProperty("IOMatchCategory", "NativeSoftAccelerator");
    setProperty("MetalPluginName", "NativeSoftMetal");
    setProperty("MetalPluginClassName", "NativeSoftMetalDevice");
    setProperty("NativeSandboxGrantProcess",
                "WindowServer,loginwindow,Dock,Finder,WallpaperAgent,ControlCenter,MenuBarAgent,SystemUIServer,talagentd");
    registerService();
    printf("BALDUR NativeSoftGpu: registered software Metal accelerator (MetalPluginName=NativeSoftMetal, MetalPluginClassName=NativeSoftMetalDevice)\n");
    return true;
}

IOReturn NativeSoftAccelerator::newUserClient(task_t, void *, UInt32 type, OSDictionary *, IOUserClient **handler)
{
    if (handler) {
        *handler = nullptr;
    }
    static uint32_t logged = 0;
    if (__atomic_fetch_add(&logged, 1u, __ATOMIC_RELAXED) < 16u) {
        char name[24] = {};
        proc_selfname(name, sizeof(name));
        IOLog("BALDUR NativeSoftGpu: %s open type=%#x refused (Stage 2 SW path)\n", name, (unsigned)type);
    }
    return kIOReturnUnsupported;
}

static void notePropertyRead(const char *key)
{
    if (!key || (strcmp(key, "MetalPluginName") != 0 && strcmp(key, "MetalPluginClassName") != 0)) {
        return;
    }
    __atomic_fetch_add(&baldur_soft_gpu_prop_reads, 1u, __ATOMIC_RELAXED);
    char name[24] = {};
    proc_selfname(name, sizeof(name));
    static uint32_t logged = 0;
    static uint32_t wsLogged = 0;
    const bool isWs = (strcmp(name, "WindowServer") == 0);
    if ((isWs && __atomic_fetch_add(&wsLogged, 1u, __ATOMIC_RELAXED) < 16u) ||
        __atomic_fetch_add(&logged, 1u, __ATOMIC_RELAXED) < 24u) {
        printf("BALDUR NativeSoftGpu: %s reads %s\n", name, key);
    }
}

OSObject *NativeSoftAccelerator::copyProperty(const OSSymbol *key) const
{
    if (!key) {
        return nullptr;
    }
    notePropertyRead(key->getCStringNoCopy());
    return IORegistryEntry::copyProperty(key);
}

OSObject *NativeSoftAccelerator::copyProperty(const OSString *key) const
{
    if (!key) {
        return nullptr;
    }
    notePropertyRead(key->getCStringNoCopy());
    return IORegistryEntry::copyProperty(key);
}

OSObject *NativeSoftAccelerator::copyProperty(const char *key) const
{
    if (!key) {
        return nullptr;
    }
    notePropertyRead(key);
    return IORegistryEntry::copyProperty(key);
}
