// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS 27.3 IOKit MMIO, contiguous DMA helpers, and IO80211Controller /
// IO80211Interface / IOUserClient publication for BaldurWifi (WCN7860).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/copyio.h>
#include <libkern/libkern.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <stdint.h>
#include <string.h>

#include "BaldurWifi.h"
#include "PeachApple80211.h"

extern "C" void proc_selfname(void *, int);
extern "C" int proc_selfpid(void);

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

/* macOS 27.3 IO80211APIUserClient ABI (verified against Sm8750Wifi80211Uc.h):
 *   selector 0: Apple80211 request in 0x3c30-byte structure
 *   selector 1: useIOUCWhenPossible -> 1 byte (1)
 *   selector 5: useEventPipe -> 1 byte (0: keep BSD kernel-event socket)
 *   selector 6: Apple80211 request in 0x3c030-byte structure
 *   selector 7: DriverKit support -> 1 byte (0)
 */
constexpr uint32_t kUcSmallBytes = 0x3c30u;
constexpr uint32_t kUcLargeBytes = 0x3c030u;
constexpr uint32_t kUcCmdAt      = 0x0u;
constexpr uint32_t kUcLenAt      = 0x4u;
constexpr uint32_t kUcDataAt     = 0x8u;
constexpr uint32_t kUcNameAt     = 0x3c08u;
constexpr uint32_t kUcTypeAt     = 0x3c18u;
constexpr uint32_t kUcValAt      = 0x3c1cu;
constexpr uint32_t kUcGetCmd     = 0xc02869c9u;
constexpr uint32_t kUcSetCmd     = 0x802869c8u;

constexpr uint32_t kUcSelRequest    = 0u;
constexpr uint32_t kUcSelUseIouc    = 1u;
constexpr uint32_t kUcSelUsePipe    = 5u;
constexpr uint32_t kUcSelRequestBig = 6u;
constexpr uint32_t kUcSelDkSupport  = 7u;

struct UcAppleReq {
    char interface[16];
    int32_t type;
    int32_t value;
    uint32_t length;
    uint32_t pad;
    user_addr_t data;
};
static_assert(sizeof(UcAppleReq) == 40 && __builtin_offsetof(UcAppleReq, data) == 32,
              "UcAppleReq ABI");

struct UcCopyCtx {
    const uint8_t *inBase = nullptr;
    uint32_t inBytes = 0;
    bool inlineSet = false;
    uint8_t *directOut = nullptr;
    uint32_t directOutBytes = 0;
    IOMemoryDescriptor *directOutDesc = nullptr;
    uint64_t directOutToken = 0;
};

bool inKernelRange(uint64_t addr, size_t len, const void *base, uint32_t bytes, uint32_t &off)
{
    if (!base || !bytes) return false;
    const uint64_t b = reinterpret_cast<uintptr_t>(base);
    if (addr < b) return false;
    const uint64_t d = addr - b;
    if (d > bytes || len > static_cast<size_t>(bytes) - static_cast<size_t>(d)) return false;
    off = static_cast<uint32_t>(d);
    return true;
}

int ucCopyIn(void *raw, user_addr_t from, void *to, size_t len)
{
    auto *ctx = static_cast<UcCopyCtx *>(raw);
    uint32_t off = 0;
    if (ctx && ctx->inlineSet && inKernelRange(from, len, ctx->inBase, ctx->inBytes, off)) {
        memcpy(to, ctx->inBase + off, len);
        return 0;
    }
    const int err = copyin(from, to, len);
    if (!err || !ctx) return err;
    if (inKernelRange(from, len, ctx->inBase, ctx->inBytes, off)) {
        memcpy(to, ctx->inBase + off, len);
        return 0;
    }
    return err;
}

int ucCopyOut(void *raw, const void *from, user_addr_t to, size_t len)
{
    auto *ctx = static_cast<UcCopyCtx *>(raw);
    if (ctx && ctx->directOutDesc && to >= ctx->directOutToken &&
        to - ctx->directOutToken <= ctx->directOutBytes &&
        len <= static_cast<size_t>(ctx->directOutBytes) - static_cast<size_t>(to - ctx->directOutToken)) {
        const IOByteCount written = ctx->directOutDesc->writeBytes(
            static_cast<IOByteCount>(to - ctx->directOutToken), from, static_cast<IOByteCount>(len));
        return written == static_cast<IOByteCount>(len) ? 0 : EFAULT;
    }
    if (ctx && ctx->directOut) {
        const uint64_t dbase = reinterpret_cast<uintptr_t>(ctx->directOut);
        if (to >= dbase && to - dbase <= ctx->directOutBytes &&
            len <= static_cast<size_t>(ctx->directOutBytes) - static_cast<size_t>(to - dbase)) {
            memcpy(ctx->directOut + (to - dbase), from, len);
            return 0;
        }
    }
    return copyout(from, to, len);
}

bool callerCanOpenWifiUc(task_t task)
{
    if (!task) return false;
    OSObject *ent = IOUserClient::copyClientEntitlement(task, "com.apple.wlan.authentication");
    const bool entitled = (ent == kOSBooleanTrue);
    OSSafeReleaseNULL(ent);
    if (entitled) return true;
    return IOUserClient::clientHasPrivilege(static_cast<void *>(task), kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
}

}  // namespace

class BaldurWifi80211Uc : public IOUserClient {
    OSDeclareDefaultStructors(BaldurWifi80211Uc)
    uint64_t fCalls = 0;
    uint32_t fSeenSel = 0;
    bool fAdmin = false;
    bool fWlanEntitled = false;
    int fPid = 0;
    char fProc[24] = {};
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;
};

OSDefineMetaClassAndStructors(BaldurWifi80211Uc, IOUserClient)

bool BaldurWifi80211Uc::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
        return false;
    }
    fAdmin = IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
    OSObject *ent = owningTask ? IOUserClient::copyClientEntitlement(owningTask, "com.apple.wlan.authentication") : nullptr;
    fWlanEntitled = (ent == kOSBooleanTrue);
    OSSafeReleaseNULL(ent);
    fPid = proc_selfpid();
    bzero(fProc, sizeof(fProc));
    proc_selfname(fProc, sizeof(fProc));
    printf("[BALDUR-WIFI-UC] opened by %s[%d] type=%u admin=%u ent=%u\n",
           fProc, fPid, (unsigned)type, fAdmin ? 1u : 0u, fWlanEntitled ? 1u : 0u);
    return true;
}

IOReturn BaldurWifi80211Uc::clientClose()
{
    terminate();
    return kIOReturnSuccess;
}

IOReturn BaldurWifi80211Uc::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                           IOExternalMethodDispatch *, OSObject *, void *)
{
    if (!args) return kIOReturnBadArgument;
    ++fCalls;

    if (selector == kUcSelUseIouc || selector == kUcSelUsePipe || selector == kUcSelDkSupport) {
        const uint8_t val = (selector == kUcSelUseIouc) ? 1u : 0u;
        if (args->structureOutput && args->structureOutputSize >= 1u) {
            *static_cast<uint8_t *>(args->structureOutput) = val;
            args->structureOutputSize = 1u;
        } else if (args->scalarOutput && args->scalarOutputCount >= 1u) {
            args->scalarOutput[0] = val;
        } else {
            return kIOReturnBadArgument;
        }
        if (selector < 16u && !(fSeenSel & (1u << selector))) {
            fSeenSel |= (1u << selector);
            printf("[BALDUR-WIFI-UC] sel=%u -> val=%u\n", (unsigned)selector, (unsigned)val);
        }
        return kIOReturnSuccess;
    }

    if (selector != kUcSelRequest && selector != kUcSelRequestBig) {
        return kIOReturnUnsupported;
    }

    const bool large = (selector == kUcSelRequestBig);
    const uint32_t want = large ? kUcLargeBytes : kUcSmallBytes;
    const uint32_t offset = large ? (kUcLargeBytes - kUcSmallBytes) : 0u;

    uint8_t *staged = nullptr;
    const uint8_t *in = static_cast<const uint8_t *>(args->structureInput);
    uint32_t inBytes = args->structureInputSize;
    IOMemoryDescriptor *inDesc = args->structureInputDescriptor;
    bool inPrepared = false;

    IOMemoryDescriptor *outDesc = args->structureOutputDescriptor;
    bool outPrepared = false;
    uint32_t outBytes = args->structureOutputSize;

    IOReturn ret = kIOReturnBadArgument;
    if (inDesc) {
        const IOByteCount dlen = inDesc->getLength();
        if (dlen < want || dlen > UINT32_MAX) goto cleanup;
        if (inDesc->prepare(kIODirectionOut) != kIOReturnSuccess) goto cleanup;
        inPrepared = true;
        staged = static_cast<uint8_t *>(IOMallocData(want));
        if (!staged) { ret = kIOReturnNoMemory; goto cleanup; }
        if (inDesc->readBytes(0, staged, want) != want) goto cleanup;
        in = staged;
        inBytes = want;
    }
    if (!in || inBytes < want) goto cleanup;

    if (outDesc) {
        const IOByteCount odlen = outDesc->getLength();
        if (odlen > UINT32_MAX) goto cleanup;
        outBytes = static_cast<uint32_t>(odlen);
        if (args->structureOutputDescriptorSize && args->structureOutputDescriptorSize < outBytes) {
            outBytes = args->structureOutputDescriptorSize;
        }
        if (outDesc->prepare(kIODirectionIn) != kIOReturnSuccess) goto cleanup;
        outPrepared = true;
    }

    {
        uint32_t cmd = 0, length = 0, type = 0;
        int32_t val = 0;
        uint64_t data = 0;
        memcpy(&cmd, in + kUcCmdAt, 4);
        memcpy(&length, in + kUcLenAt, 4);
        memcpy(&data, in + kUcDataAt, 8);
        memcpy(&type, in + offset + kUcTypeAt, 4);
        memcpy(&val, in + offset + kUcValAt, 4);
        if (cmd != kUcGetCmd && cmd != kUcSetCmd) goto cleanup;

        UcAppleReq rq;
        bzero(&rq, sizeof(rq));
        memcpy(rq.interface, in + offset + kUcNameAt, sizeof(rq.interface));
        rq.interface[sizeof(rq.interface) - 1] = '\0';
        rq.type = static_cast<int32_t>(type);
        rq.value = val;
        rq.length = length;
        rq.data = static_cast<user_addr_t>(data);

        UcCopyCtx ucio;
        ucio.inBase = in;
        ucio.inBytes = inBytes;

        if (cmd == kUcGetCmd && outDesc && outBytes) {
            ucio.directOutDesc = outDesc;
            ucio.directOutBytes = outBytes;
            ucio.directOutToken = 0xffffffffffff0000ull;
            rq.data = static_cast<user_addr_t>(ucio.directOutToken);
            rq.length = outBytes;
        } else if (cmd == kUcGetCmd && args->structureOutput && args->structureOutputSize) {
            ucio.directOut = static_cast<uint8_t *>(args->structureOutput);
            ucio.directOutBytes = args->structureOutputSize;
            rq.data = reinterpret_cast<user_addr_t>(args->structureOutput);
            rq.length = args->structureOutputSize;
        }

        if (cmd == kUcSetCmd && length > 0 && length <= inBytes - kUcDataAt) {
            ucio.inlineSet = true;
            rq.data = reinterpret_cast<user_addr_t>(in + kUcDataAt);
        }

        if (cmd == kUcSetCmd && !fAdmin && !fWlanEntitled) {
            printf("[BALDUR-WIFI-UC] SET t=%u refused for %s[%d]\n", (unsigned)type, fProc, fPid);
            ret = kIOReturnNotPrivileged;
            goto cleanup;
        }

        const int err = peach_apple80211_ioctl_ex(
            static_cast<u_long>(cmd), &rq, (fAdmin || fWlanEntitled) ? 1 : 0,
            &ucCopyIn, &ucCopyOut, &ucio);

        if (cmd == kUcGetCmd && (ucio.directOut || ucio.directOutDesc)) {
            uint32_t answered = rq.length < ucio.directOutBytes ? rq.length : ucio.directOutBytes;
            if (!err && answered == 0u && ucio.directOutBytes >= 4u) {
                uint32_t v = static_cast<uint32_t>(rq.value);
                if (ucio.directOutDesc) {
                    (void)ucio.directOutDesc->writeBytes(0, &v, sizeof(v));
                } else {
                    memcpy(ucio.directOut, &v, sizeof(v));
                }
                answered = sizeof(v);
            }
            if (ucio.directOutDesc) args->structureOutputDescriptorSize = answered;
            else args->structureOutputSize = answered;
        } else if (cmd == kUcSetCmd) {
            uint32_t pair[2] = { rq.length, static_cast<uint32_t>(rq.value) };
            if (args->structureOutput && args->structureOutputSize >= sizeof(pair)) {
                memcpy(args->structureOutput, pair, sizeof(pair));
                args->structureOutputSize = sizeof(pair);
            } else if (outDesc && outBytes >= sizeof(pair)) {
                (void)outDesc->writeBytes(0, pair, sizeof(pair));
                args->structureOutputDescriptorSize = sizeof(pair);
            }
        }
        ret = (err == 0) ? kIOReturnSuccess : (err > 0 ? static_cast<IOReturn>(err) : kIOReturnError);
    }

cleanup:
    if (outPrepared && outDesc) (void)outDesc->complete(kIODirectionIn);
    if (inPrepared && inDesc) (void)inDesc->complete(kIODirectionOut);
    if (staged) {
        volatile uint8_t *z = staged;
        for (uint32_t i = 0; i < want; ++i) z[i] = 0;
        IOFreeData(staged, want);
    }
    return ret;
}

class BaldurWifiController : public IOService {
    OSDeclareDefaultStructors(BaldurWifiController)
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(BaldurWifiController, IOService)

IOReturn BaldurWifiController::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                             OSDictionary *, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != 0u) return kIOReturnUnsupported;
    BaldurWifi80211Uc *uc = OSTypeAlloc(BaldurWifi80211Uc);
    if (!uc || !uc->initWithTask(owningTask, securityID, type)) {
        OSSafeReleaseNULL(uc);
        return kIOReturnNotPermitted;
    }
    if (!uc->attach(this) || !uc->start(this)) {
        uc->detach(this);
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

class BaldurWifiInterface : public IOService {
    OSDeclareDefaultStructors(BaldurWifiInterface)
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(BaldurWifiInterface, IOService)

IOReturn BaldurWifiInterface::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                            OSDictionary *, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != 0u) return kIOReturnUnsupported;
    BaldurWifi80211Uc *uc = OSTypeAlloc(BaldurWifi80211Uc);
    if (!uc || !uc->initWithTask(owningTask, securityID, type)) {
        OSSafeReleaseNULL(uc);
        return kIOReturnNotPermitted;
    }
    if (!uc->attach(this) || !uc->start(this)) {
        uc->detach(this);
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

extern "C" IOReturn baldur_wifi_open_user_client(IOService *provider, task_t owningTask,
                                                 void *securityID, UInt32 type,
                                                 IOUserClient **handler)
{
    if (!provider || !handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != 0u) return kIOReturnUnsupported;
    BaldurWifi80211Uc *uc = OSTypeAlloc(BaldurWifi80211Uc);
    if (!uc || !uc->initWithTask(owningTask, securityID, type)) {
        OSSafeReleaseNULL(uc);
        return kIOReturnNoMemory;
    }
    if (!uc->attach(provider) || !uc->start(provider)) {
        uc->detach(provider);
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

static volatile uint32_t gWifiPublished = 0;

extern "C" int peach_wlan_publish(const char *name, const unsigned char *mac)
{
    const char *ifname = (name && name[0]) ? name : "en1";
    unsigned unit = 1u;
    if (ifname[0] == 'e' && ifname[1] == 'n' && ifname[2] >= '0' && ifname[2] <= '9') {
        unit = static_cast<unsigned>(ifname[2] - '0');
    }

    if (!__atomic_exchange_n(&gWifiPublished, 1u, __ATOMIC_ACQ_REL)) {
        IOService *resources = IOService::getResourceService();
        if (resources) {
            BaldurWifiController *ctrl = OSTypeAlloc(BaldurWifiController);
            BaldurWifiInterface *iface = OSTypeAlloc(BaldurWifiInterface);
            if (ctrl && iface && ctrl->init() && iface->init()) {
                static const char kGrant[] =
                    "airportd,ControlCenter,sharingd,wifivelocityd,wifip2pd,configd";
                OSData *macData = mac ? OSData::withBytes(mac, 6) : nullptr;
                ctrl->setName("BaldurWifiController");
                ctrl->setProperty("IOClassNameOverride", "IO80211Controller");
                ctrl->setProperty("IOBuiltin", kOSBooleanTrue);
                ctrl->setProperty("IOInterfaceName", ifname);
                ctrl->setProperty("IOInterfaceNamePrefix", "en");
                ctrl->setProperty("IO80211InterfaceRole", "Infrastructure");
                ctrl->setProperty("IOUserClientClass", "BaldurWifi80211Uc");
                ctrl->setProperty("NativeSandboxGrantProcess", kGrant);
                if (macData) ctrl->setProperty("IOMACAddress", macData);

                iface->setName("IO80211Interface");
                iface->setProperty("IOClassNameOverride", "IO80211Interface");
                iface->setProperty("IOBuiltin", kOSBooleanTrue);
                iface->setProperty("IOInterfaceName", ifname);
                iface->setProperty("IOInterfaceNamePrefix", "en");
                iface->setProperty("IOInterfaceUnit", static_cast<uint64_t>(unit), 32);
                iface->setProperty("IO80211InterfaceRole", "Infrastructure");
                iface->setProperty("IOUserClientClass", "BaldurWifi80211Uc");
                iface->setProperty("NativeSandboxGrantProcess", kGrant);
                if (macData) iface->setProperty("IOMACAddress", macData);
                OSSafeReleaseNULL(macData);

                if (ctrl->attach(resources) && ctrl->start(resources)) {
                    if (iface->attach(ctrl) && iface->start(ctrl)) {
                        iface->registerService();
                    }
                    ctrl->registerService();
                    printf("[BALDUR-WIFI] published IOKit IO80211Controller + IO80211Interface (%s, unit=%u)\n",
                           ifname, unit);
                }
            }
            OSSafeReleaseNULL(iface);
            OSSafeReleaseNULL(ctrl);
        }
    }

    peach_apple80211_publish_initial();
    printf("[BALDUR-WIFI] BSD/Apple80211 interface %s ready (mac %02x:%02x:%02x:%02x:%02x:%02x)\n",
           ifname, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return 0;
}

extern "C" uintptr_t baldur_wifi_alloc_dma_raw(size_t bytes, uint64_t *pa_out)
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
    /* Descriptor stays permanently retained for the lifetime of the Wi-Fi driver. */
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
