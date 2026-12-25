// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR macOS 27.3 primary en0 (IOEthernetController) with unified WCN7860 IO80211 Wi-Fi mode.
//
// Why macOS needs en0 early: IOTimeSyncFamily derives the TimeSync clock ID from the MAC
// address of the built-in primary interface; without en0, clocksyncd never publishes a
// TimeSync clock and WindowServer waits indefinitely instead of presenting frames.
//
// When baldur-wifi=1 is set, this same IOEthernetController + IOEthernetInterface en0 acts
// as macOS 27.3's native built-in Wi-Fi interface (same pattern as the sibling 802.11 driver):
//   - configureInterface() sets IFF_UP + IFNET_SUBFAMILY_WIFI (3) before BSD attachment,
//     plus IOClassNameOverride="IO80211Interface" / IO80211InterfaceRole="Infrastructure" /
//     IOBuiltin=true / IOPrimaryInterface=true;
//   - controller carries IOClassNameOverride="IO80211Controller" + IOInterfaceName="en0" +
//     IO80211InterfaceRole="Infrastructure" and overrides IOService::newUserClient() to open
//     BaldurWifi80211Uc (type 0);
//   - BSD interface filter (iflt_attach) routes SIOCSA80211 / SIOCGA80211 / SIOCGIFMEDIA
//     straight to PeachApple80211;
//   - outputPacket() & link state bridge directly to PeachNet when WCN7860 finishes init.
//
// Adopted at runtime against the live prelinked IONetworkingFamily IOEthernetController
// vtable and metaclass (zero IONetworkingFamily link symbols, zero external SDK headers).

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/copyio.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <net/if.h>
#include <net/if_media.h>
#include <net/kpi_interface.h>
#include <net/kpi_interfacefilter.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include <sys/errno.h>
#include <sys/sockio.h>
#include <stdint.h>
#include <string.h>

#include "BaldurEthernetSlots.h"

extern kmod_info_t g_kernel_kmod_info;

/* Weak cross-archive hooks resolved by libBaldurWifi.a when linked. */
extern "C" void baldur_wifi_get_board_mac(unsigned char out[6]) __attribute__((weak_import));
extern "C" int peach_apple80211_ioctl(u_long command, void *data) __attribute__((weak_import));
extern "C" IOReturn baldur_wifi_open_user_client(IOService *provider, task_t owningTask,
                                                 void *securityID, UInt32 type,
                                                 IOUserClient **handler) __attribute__((weak_import));

#ifndef EJUSTRETURN
#define EJUSTRETURN (-2)
#endif

namespace {

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1; /* "_ZTV15OSMetaClassBase" */

/* Verified 26C5035r IOEthernetController vtable slots & PAC diversities. */
constexpr unsigned kSlotGetMetaClass          = 7;   /* 0xfffc */
constexpr unsigned kSlotStart                 = 190; /* 0x3c68 */
constexpr unsigned kSlotStop                  = 191; /* 0xb085 */
constexpr unsigned kSlotOutputPacket          = 273; /* 0x9848 */
constexpr unsigned kSlotGetFeatures           = 274; /* 0xe6e8 */
constexpr unsigned kSlotFreePacket            = 303; /* 0xa2d8 */
constexpr unsigned kSlotPublishMediumDict     = 308; /* 0xbe65 */
constexpr unsigned kSlotSetSelectedMedium     = 309; /* 0x70a1 */
constexpr unsigned kSlotSetLinkStatus         = 310; /* 0x6eee */
constexpr unsigned kSlotEnable                = 316; /* 0x6f6f */
constexpr unsigned kSlotDisable               = 317; /* 0x1804 */
constexpr unsigned kSlotAttachInterface       = 318; /* 0x5f28 */
constexpr unsigned kSlotDetachInterface       = 319; /* 0xac19 */
constexpr unsigned kSlotConfigureInterface    = 321; /* 0xb032 */
constexpr unsigned kSlotGetHwAddress          = 362; /* 0xe6df (pure virtual in family) */
constexpr unsigned kSlotSetMulticastMode      = 364; /* 0xc8ed */
constexpr unsigned kSlotSetMulticastList      = 365; /* 0xc02e */
constexpr unsigned kSlotSetPromiscMode        = 366; /* 0x7a53 */

constexpr uint32_t kIONetworkFeatureNoBSDWait = 0x00000001u;
constexpr uint32_t kIONetworkLinkValid        = 0x00000001u;
constexpr uint32_t kIONetworkLinkActive       = 0x00000002u;
constexpr uint32_t kIOReturnOutputSuccess     = 0x00000000u;
constexpr uint32_t kIOMediumIEEE80211Auto     = static_cast<uint32_t>(IFM_IEEE80211 | IFM_AUTO);
constexpr uint32_t kSiocSa80211               = 0x802869c8u;
constexpr uint32_t kSiocGa80211               = 0xc02869c9u;
constexpr uint64_t kWifiLinkSpeedBps          = 866000000ULL;

constexpr const char kWifiGrantProcesses[] =
    "airportd,ControlCenter,sharingd,wifivelocityd,wifip2pd,configd,rapportd";

struct BaldurEthObj {
    uint8_t familyStorage[BALDUR_ETH_INSTANCE_SIZE];
    IOService *iface;
    const void *medium;
    uint8_t mac[6];
    uint8_t wifiMode;
    uint8_t enabled;
};

static_assert(offsetof(BaldurEthObj, iface) == BALDUR_ETH_INSTANCE_SIZE,
              "Family storage must match 26C5035r IOEthernetController instance size");

class BaldurEthernetMetaClass final : public OSMetaClass {
public:
    static void *operator new(size_t, void *p) noexcept { return p; }
    BaldurEthernetMetaClass(const char *name, const OSMetaClass *superClass, unsigned int size)
        : OSMetaClass(name, superClass, size) {}
    OSObject *alloc() const override { return nullptr; }
};

alignas(BaldurEthernetMetaClass) unsigned char gEthMetaStorage[sizeof(BaldurEthernetMetaClass)];
const OSMetaClass *gEthMeta;
const volatile uint64_t *gLiveFamilyVtable;
uint64_t gAdoptedVtable[BALDUR_ETH_SLOT_COUNT];
uintptr_t gFamilySlide;
unsigned gSlotNewUc4;
unsigned gSlotNewUc5;

BaldurEthObj *volatile gActiveController;
ifnet_t volatile gEn0Ifnet;
interface_filter_t gWifiFilter;
int (*volatile gWifiTxCb)(void *mbuf);
volatile uint32_t gWifiLinkUp;
volatile uint32_t gWifiModeEnabled;

bool canonicalKernelVa(uintptr_t addr)
{
    return (addr >> 48) == 0xffffull && (addr & 1u) == 0;
}

template <typename Fn>
Fn familyLiveFn(uintptr_t fixtureVa)
{
    uintptr_t addr = fixtureVa + gFamilySlide;
    if (!canonicalKernelVa(addr) || (addr & 3u) != 0) {
        return nullptr;
    }
    uint32_t prologue = 0;
    memcpy(&prologue, (const void *)addr, sizeof(prologue));
    if (prologue != 0xd503245fu) { /* bti c */
        return nullptr;
    }
    return reinterpret_cast<Fn>(
        ptrauth_sign_unauthenticated((void *)addr, ptrauth_key_function_pointer, 0));
}

template <typename Fn>
Fn familySlot(unsigned slot)
{
    const volatile uint64_t *entryPtr = &gLiveFamilyVtable[slot];
    uintptr_t signedEntry = (uintptr_t)entryPtr[0];
    uint16_t div = baldur_eth_slot_diversity[slot];
    void *resigned = ptrauth_auth_and_resign(
        (void *)signedEntry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)(uintptr_t)entryPtr, div),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(resigned);
}

void installOverride(unsigned slot, void *fn)
{
    uint16_t div = baldur_eth_slot_diversity[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&gAdoptedVtable[slot], div));
    gAdoptedVtable[slot] = (uint64_t)(uintptr_t)signedPtr;
}

unsigned findIoServiceSlotByDiv(uint16_t wantDiv)
{
    unsigned found = 0;
    unsigned hits = 0;
    for (unsigned s = 170; s < 272 && s < BALDUR_ETH_SLOT_COUNT; ++s) {
        if (baldur_eth_slot_diversity[s] == wantDiv) {
            found = s;
            ++hits;
        }
    }
    return (hits == 1u) ? found : 0u;
}

void deriveBoardMac(uint8_t out[6])
{
    if (&baldur_wifi_get_board_mac != nullptr && gWifiModeEnabled) {
        baldur_wifi_get_board_mac(out);
        return;
    }
    uint64_t seed = 0x0055463332334254ull; /* "TB323FU\0" fallback */
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) {
            uint64_t chip = 0;
            memcpy(&chip, id->getBytesNoCopy(), sizeof(chip));
            if (chip != 0) {
                seed = chip;
            }
        }
        chosen->release();
    }
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8; ++i) {
        h = (h ^ ((seed >> (8 * i)) & 0xffu)) * 0x100000001b3ull;
    }
    for (unsigned i = 0; i < 6; ++i) {
        out[i] = (uint8_t)(h >> (8 * i));
    }
    out[0] = (uint8_t)((out[0] & 0xfeu) | 0x02u); /* locally administered, unicast */
}

const OSMetaClass *eth_getMetaClass(const void *)
{
    return gEthMeta;
}

uint32_t eth_getFeatures(const void *)
{
    return kIONetworkFeatureNoBSDWait;
}

IOReturn eth_getHardwareAddress(void *self, void *out)
{
    if (!self || !out) {
        return kIOReturnBadArgument;
    }
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    memcpy(out, obj->mac, sizeof(obj->mac));
    return kIOReturnSuccess;
}

void applyLinkStatus(BaldurEthObj *obj, bool up)
{
    if (!obj) {
        return;
    }
    typedef bool (*SetLinkFn)(void *, uint32_t, const void *, uint64_t, void *);
    SetLinkFn setLink = familySlot<SetLinkFn>(kSlotSetLinkStatus);
    if (up) {
        const uint64_t speed = obj->wifiMode ? kWifiLinkSpeedBps : 1000000000ULL;
        setLink(obj, kIONetworkLinkValid | kIONetworkLinkActive, obj->medium, speed, nullptr);
    } else {
        setLink(obj, kIONetworkLinkValid, nullptr, 0ULL, nullptr);
    }
}

IOReturn eth_enable(void *self, void *)
{
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    obj->enabled = 1;
    if (obj->wifiMode) {
        applyLinkStatus(obj, __atomic_load_n(&gWifiLinkUp, __ATOMIC_ACQUIRE) != 0u);
    } else {
        applyLinkStatus(obj, true);
    }
    return kIOReturnSuccess;
}

IOReturn eth_disable(void *self, void *)
{
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    obj->enabled = 0;
    applyLinkStatus(obj, false);
    return kIOReturnSuccess;
}

uint32_t eth_outputPacket(void *self, void *mbuf, void *)
{
    if (!mbuf) {
        return kIOReturnOutputSuccess;
    }
    int (*tx)(void *) = __atomic_load_n(&gWifiTxCb, __ATOMIC_ACQUIRE);
    if (tx) {
        (void)tx(mbuf); /* tx owns mbuf (enqueues or frees) */
        return kIOReturnOutputSuccess;
    }
    typedef void (*FreePktFn)(void *, void *, uint32_t);
    FreePktFn freePkt = familySlot<FreePktFn>(kSlotFreePacket);
    freePkt(self, mbuf, 0);
    return kIOReturnOutputSuccess;
}

IOReturn eth_setMulticastMode(void *, bool) { return kIOReturnSuccess; }
IOReturn eth_setMulticastList(void *, void *, uint32_t) { return kIOReturnSuccess; }
IOReturn eth_setPromiscuousMode(void *, bool) { return kIOReturnSuccess; }

IOReturn eth_newUserClient4(void *self, task_t owningTask, void *securityID,
                            UInt32 type, IOUserClient **handler)
{
    if (gWifiModeEnabled && type == 0u && &baldur_wifi_open_user_client != nullptr) {
        return baldur_wifi_open_user_client(reinterpret_cast<IOService *>(self),
                                            owningTask, securityID, type, handler);
    }
    typedef IOReturn (*BaseUc4Fn)(void *, task_t, void *, UInt32, IOUserClient **);
    return familySlot<BaseUc4Fn>(gSlotNewUc4)(self, owningTask, securityID, type, handler);
}

IOReturn eth_newUserClient5(void *self, task_t owningTask, void *securityID,
                            UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (gWifiModeEnabled && type == 0u && &baldur_wifi_open_user_client != nullptr) {
        return baldur_wifi_open_user_client(reinterpret_cast<IOService *>(self),
                                            owningTask, securityID, type, handler);
    }
    typedef IOReturn (*BaseUc5Fn)(void *, task_t, void *, UInt32, OSDictionary *, IOUserClient **);
    return familySlot<BaseUc5Fn>(gSlotNewUc5)(self, owningTask, securityID, type, properties, handler);
}

bool eth_configureInterface(void *self, IOService *netif)
{
    typedef bool (*BaseCfgFn)(void *, IOService *);
    if (!familySlot<BaseCfgFn>(kSlotConfigureInterface)(self, netif)) {
        return false;
    }
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    if (!obj->wifiMode || !netif) {
        return true;
    }

    typedef bool (*SetFlagsFn)(void *, uint16_t, uint16_t);
    typedef bool (*SetSubtypeFn)(void *, uint32_t);
    SetFlagsFn setFlags = familyLiveFn<SetFlagsFn>(BALDUR_NETIF_SET_FLAGS_VA);
    SetSubtypeFn setSubtype = familyLiveFn<SetSubtypeFn>(BALDUR_NETIF_SET_SUBTYPE_VA);

    bool flagsOk = setFlags ? setFlags(netif, static_cast<uint16_t>(IFF_UP), 0u) : false;
    bool subOk = setSubtype ? setSubtype(netif, IFNET_SUBFAMILY_WIFI) : false;

    netif->setProperty("IOBuiltin", kOSBooleanTrue);
    netif->setProperty("IOPrimaryInterface", kOSBooleanTrue);
    netif->setProperty("IOClassNameOverride", "IO80211Interface");
    netif->setProperty("IO80211InterfaceRole", "Infrastructure");
    netif->setProperty("IOInterfaceName", "en0");
    netif->setProperty("IOInterfaceNamePrefix", "en");
    netif->setProperty("NativeSandboxGrantProcess", kWifiGrantProcesses);

    printf("BALDUR Ethernet: configureInterface Wi-Fi en0 flags_up=%d subtype_wifi=%d\n",
           flagsOk ? 1 : 0, subOk ? 1 : 0);
    return true;
}

errno_t wifiFilterIoctl(void *, ifnet_t, protocol_family_t, unsigned long cmd, void *arg)
{
    if (!arg) {
        return EOPNOTSUPP;
    }
    if (cmd == kSiocSa80211 || cmd == kSiocGa80211) {
        if (&peach_apple80211_ioctl != nullptr) {
            int err = peach_apple80211_ioctl(cmd, arg);
            /* Consume the ioctl in the filter (EJUSTRETURN maps to 0 in
             * dlil's ifnet_ioctl) instead of letting it fall through to the
             * protocol and interface handlers. */
            return err ? err : EJUSTRETURN;
        }
        return ENXIO;
    }
    if (cmd == SIOCGIFMEDIA) {
        struct ifmediareq *m = reinterpret_cast<struct ifmediareq *>(arg);
        int medium = IFM_IEEE80211 | IFM_AUTO;
        user_addr_t list = reinterpret_cast<user_addr_t>(m->ifm_ulist);
        int err = (list && m->ifm_count > 0) ? copyout(&medium, list, sizeof(medium)) : 0;
        m->ifm_current = m->ifm_active = medium;
        m->ifm_mask = 0;
        m->ifm_count = 1;
        m->ifm_status = IFM_AVALID | (__atomic_load_n(&gWifiLinkUp, __ATOMIC_ACQUIRE) ? IFM_ACTIVE : 0);
        return err ? err : EJUSTRETURN;
    }
    return EOPNOTSUPP;
}

void wifiFilterDetached(void *, ifnet_t)
{
    gWifiFilter = nullptr;
}

void attachWifiFilterIfReady(BaldurEthObj *obj)
{
    if (!obj || !obj->iface) {
        return;
    }
    typedef ifnet_t (*GetIfnetFn)(const void *);
    GetIfnetFn getIfnet = familyLiveFn<GetIfnetFn>(BALDUR_NETIF_GET_IFNET_VA);

    ifnet_t ifp = nullptr;
    for (unsigned tries = 0; tries < 200u; ++tries) {
        if (getIfnet) {
            ifp = getIfnet(obj->iface);
        }
        if (ifp) {
            break;
        }
        IOSleep(50);
    }
    if (!ifp) {
        printf("BALDUR Ethernet: iface ifnet did not appear within 10s\n");
        return;
    }
    __atomic_store_n(&gEn0Ifnet, ifp, __ATOMIC_RELEASE);

    char bsdName[16] = {};
    const char *ifn = ifnet_name(ifp);
    snprintf(bsdName, sizeof(bsdName), "%s%u", ifn ? ifn : "en", (unsigned)ifnet_unit(ifp));
    IOService *svc = reinterpret_cast<IOService *>(obj);
    svc->setProperty("IOInterfaceName", bsdName);
    obj->iface->setProperty("IOInterfaceName", bsdName);

    if (!obj->wifiMode) {
        return;
    }
    struct iff_filter filter = {};
    filter.iff_cookie = obj;
    filter.iff_name = "org.baldur.driver.BaldurWifi80211";
    filter.iff_protocol = 0;
    filter.iff_ioctl = wifiFilterIoctl;
    filter.iff_detached = wifiFilterDetached;
    errno_t err = iflt_attach(ifp, &filter, &gWifiFilter);
    printf("BALDUR Ethernet: wifi ifnet=%s (%p) family=%u subfamily=%u flags=%#x filter=%d\n",
           bsdName, (void *)ifp, (unsigned)ifnet_family(ifp), (unsigned)ifnet_subfamily(ifp),
           (unsigned)ifnet_flags(ifp), (int)err);
}

bool eth_start(void *self, IOService *provider)
{
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    IOService *svc = reinterpret_cast<IOService *>(self);
    obj->wifiMode = gWifiModeEnabled ? 1u : 0u;
    deriveBoardMac(obj->mac);
    printf("BALDUR Ethernet: start wifiMode=%u MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
           (unsigned)obj->wifiMode,
           obj->mac[0], obj->mac[1], obj->mac[2], obj->mac[3], obj->mac[4], obj->mac[5]);

    typedef bool (*BaseStartFn)(void *, IOService *);
    BaseStartFn baseStart = familySlot<BaseStartFn>(kSlotStart);
    if (!baseStart(self, provider)) {
        printf("BALDUR Ethernet: base IONetworkController::start failed\n");
        return false;
    }

    if (obj->wifiMode) {
        /* Publish IEEE 802.11 Auto medium so CoreWLAN / SystemConfiguration identify en0 as Wi-Fi. */
        typedef OSObject *(*MedFactoryFn)(uint32_t, uint64_t, uint32_t, uint32_t, const char *);
        typedef bool (*MedAddFn)(OSDictionary *, const OSObject *);
        typedef const void *(*MedGetFn)(const OSDictionary *, uint32_t, uint32_t);
        typedef bool (*PubMedFn)(void *, const OSDictionary *);
        typedef bool (*SelMedFn)(void *, const void *);

        MedFactoryFn makeMed = familyLiveFn<MedFactoryFn>(BALDUR_MEDIUM_FACTORY_VA);
        MedAddFn addMed = familyLiveFn<MedAddFn>(BALDUR_MEDIUM_ADD_VA);
        MedGetFn getMed = familyLiveFn<MedGetFn>(BALDUR_MEDIUM_GET_TYPE_VA);
        if (makeMed && addMed && getMed) {
            OSDictionary *dict = OSDictionary::withCapacity(1);
            OSObject *med = makeMed(kIOMediumIEEE80211Auto, kWifiLinkSpeedBps, 0u, 0u, nullptr);
            if (dict && med && addMed(dict, med)) {
                PubMedFn pubMed = familySlot<PubMedFn>(kSlotPublishMediumDict);
                SelMedFn selMed = familySlot<SelMedFn>(kSlotSetSelectedMedium);
                if (pubMed(self, dict)) {
                    obj->medium = getMed(dict, kIOMediumIEEE80211Auto, 0u);
                    if (obj->medium) {
                        (void)selMed(self, obj->medium);
                    }
                    printf("BALDUR Ethernet: published IEEE80211Auto medium (%p)\n", obj->medium);
                }
            }
            OSSafeReleaseNULL(med);
            OSSafeReleaseNULL(dict);
        }

        svc->setProperty("IOBuiltin", kOSBooleanTrue);
        svc->setProperty("IOClassNameOverride", "IO80211Controller");
        svc->setProperty("IOInterfaceName", "en0");
        svc->setProperty("IOInterfaceNamePrefix", "en");
        svc->setProperty("IO80211InterfaceRole", "Infrastructure");
        svc->setProperty("NativeSandboxGrantProcess", kWifiGrantProcesses);
        const uint32_t unit = 0u;
        if (OSData *reserved = OSData::withBytes(&unit, sizeof(unit))) {
            svc->setProperty("network-interface-unit-en", reserved);
            reserved->release();
        }
    } else {
        svc->setProperty("IOBuiltin", true);
    }

    typedef bool (*AttachIfFn)(void *, IOService **, bool);
    AttachIfFn attachIf = familySlot<AttachIfFn>(kSlotAttachInterface);
    IOService *iface = nullptr;
    if (!attachIf(self, &iface, true) || !iface) {
        printf("BALDUR Ethernet: attachInterface failed (iface=%p)\n", (void *)iface);
        return false;
    }
    obj->iface = iface;
    printf("BALDUR Ethernet: en0 interface attached & registered (%p, wifi=%u)\n",
           (void *)iface, (unsigned)obj->wifiMode);
    return true;
}

void eth_stop(void *self, IOService *provider)
{
    BaldurEthObj *obj = reinterpret_cast<BaldurEthObj *>(self);
    if (gWifiFilter) {
        iflt_detach(gWifiFilter);
        gWifiFilter = nullptr;
    }
    if (obj->iface) {
        typedef void (*DetachIfFn)(void *, IOService *, bool);
        DetachIfFn detachIf = familySlot<DetachIfFn>(kSlotDetachInterface);
        detachIf(self, obj->iface, true);
        obj->iface->release();
        obj->iface = nullptr;
    }
    typedef void (*BaseStopFn)(void *, IOService *);
    BaseStopFn baseStop = familySlot<BaseStopFn>(kSlotStop);
    baseStop(self, provider);
}

const OSMetaClass *findMetaClass(const char *name)
{
    const OSSymbol *sym = OSSymbol::withCString(name);
    if (!sym) {
        return nullptr;
    }
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return meta;
}

void ethernetWorker(void *, wait_result_t)
{
    uint32_t wifiArg = 0;
    (void)PE_parse_boot_argn("baldur-wifi", &wifiArg, sizeof(wifiArg));
    gWifiModeEnabled = (wifiArg == 1u) ? 1u : 0u;

    const OSMetaClass *ioEthMeta = findMetaClass("IOEthernetController");
    if (!ioEthMeta) {
        OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
        printf("BALDUR Ethernet: IONetworkingFamily load=%x\n", loaded);
        ioEthMeta = findMetaClass("IOEthernetController");
    } else {
        printf("BALDUR Ethernet: IOEthernetController already prelinked\n");
    }
    if (!ioEthMeta) {
        printf("BALDUR Ethernet: IOEthernetController metaclass missing\n");
        thread_terminate(current_thread());
        return;
    }

    unsigned int instSize = ioEthMeta->getClassSize();
    printf("BALDUR Ethernet: meta=%p size=0x%x expected=0x%x wifi=%u\n",
           (const void *)ioEthMeta, instSize, (unsigned)BALDUR_ETH_INSTANCE_SIZE,
           (unsigned)gWifiModeEnabled);
    if (instSize != BALDUR_ETH_INSTANCE_SIZE) {
        printf("BALDUR Ethernet: instance size mismatch, aborting\n");
        thread_terminate(current_thread());
        return;
    }

    uintptr_t metaAddr = (uintptr_t)ioEthMeta;
    uintptr_t slide = metaAddr - BALDUR_ETH_METACLASS_VA;
    if ((slide & 0x3fffull) != 0) {
        printf("BALDUR Ethernet: unaligned slide %llx, aborting\n", (unsigned long long)slide);
        thread_terminate(current_thread());
        return;
    }
    gFamilySlide = slide;

    uintptr_t liveVtableAddr = BALDUR_ETH_VTABLE_VA + slide;
    uintptr_t c2Addr = BALDUR_ETH_C2_VA + slide;
    if (!canonicalKernelVa(liveVtableAddr) || (liveVtableAddr & 7u) != 0 ||
        !canonicalKernelVa(c2Addr) || (c2Addr & 3u) != 0) {
        printf("BALDUR Ethernet: invalid vtable=%p or c2=%p\n",
               (void *)liveVtableAddr, (void *)c2Addr);
        thread_terminate(current_thread());
        return;
    }

    uint32_t c2Prologue = 0;
    memcpy(&c2Prologue, (const void *)c2Addr, sizeof(c2Prologue));
    if (c2Prologue != 0xd503245fu) {
        printf("BALDUR Ethernet: C2 prologue %08x != bti c at %p\n",
               c2Prologue, (void *)c2Addr);
        thread_terminate(current_thread());
        return;
    }

    const volatile uint64_t *liveVtable = (const volatile uint64_t *)liveVtableAddr;
    for (unsigned s = 0; s < BALDUR_ETH_SLOT_COUNT; ++s) {
        uintptr_t target = (uintptr_t)ptrauth_strip((void *)(uintptr_t)liveVtable[s],
                                                      ptrauth_key_function_pointer);
        if (!canonicalKernelVa(target) || (target & 3u) != 0) {
            printf("BALDUR Ethernet: live vtable slot %u invalid (%p)\n", s, (void *)target);
            thread_terminate(current_thread());
            return;
        }
    }
    gLiveFamilyVtable = liveVtable;

    /* Register runtime OSMetaClass inheriting directly from IOEthernetController::gMetaClass. */
    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    BaldurEthernetMetaClass *metaObj = new (gEthMetaStorage) BaldurEthernetMetaClass(
        "BaldurEthernet", ioEthMeta, (unsigned int)sizeof(BaldurEthObj));
    OSReturn postStatus = OSMetaClass::postModLoad(modHandle);
    gEthMeta = metaObj;
    printf("BALDUR Ethernet: metaclass=%p postModLoad=%x slide=%llx\n",
           (const void *)gEthMeta, postStatus, (unsigned long long)slide);

    /* Copy & re-sign all 400 family slots to gAdoptedVtable. */
    for (unsigned s = 0; s < BALDUR_ETH_SLOT_COUNT; ++s) {
        uint16_t div = baldur_eth_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveVtable[s],
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedVtable[s], div));
        gAdoptedVtable[s] = (uint64_t)(uintptr_t)resigned;
    }

    installOverride(kSlotGetMetaClass,      (void *)&eth_getMetaClass);
    installOverride(kSlotStart,             (void *)&eth_start);
    installOverride(kSlotStop,              (void *)&eth_stop);
    installOverride(kSlotOutputPacket,      (void *)&eth_outputPacket);
    installOverride(kSlotGetFeatures,       (void *)&eth_getFeatures);
    installOverride(kSlotEnable,            (void *)&eth_enable);
    installOverride(kSlotDisable,           (void *)&eth_disable);
    installOverride(kSlotConfigureInterface,(void *)&eth_configureInterface);
    installOverride(kSlotGetHwAddress,      (void *)&eth_getHardwareAddress);
    installOverride(kSlotSetMulticastMode,  (void *)&eth_setMulticastMode);
    installOverride(kSlotSetMulticastList,  (void *)&eth_setMulticastList);
    installOverride(kSlotSetPromiscMode,    (void *)&eth_setPromiscuousMode);

    if (gWifiModeEnabled) {
        constexpr uint16_t kDivUc4 = static_cast<uint16_t>(
            ptrauth_string_discriminator("_ZN9IOService13newUserClientEP4taskPvjPP12IOUserClient"));
        constexpr uint16_t kDivUc5 = static_cast<uint16_t>(
            ptrauth_string_discriminator("_ZN9IOService13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient"));
        gSlotNewUc4 = findIoServiceSlotByDiv(kDivUc4);
        gSlotNewUc5 = findIoServiceSlotByDiv(kDivUc5);
        if (gSlotNewUc4) {
            installOverride(gSlotNewUc4, (void *)&eth_newUserClient4);
        }
        if (gSlotNewUc5) {
            installOverride(gSlotNewUc5, (void *)&eth_newUserClient5);
        }
        printf("BALDUR Ethernet: IO80211 newUserClient slots uc4=%u(0x%04x) uc5=%u(0x%04x)\n",
               gSlotNewUc4, (unsigned)kDivUc4, gSlotNewUc5, (unsigned)kDivUc5);
    }

    BaldurEthObj *obj = (BaldurEthObj *)OSObject::operator new(sizeof(BaldurEthObj));
    if (!obj) {
        printf("BALDUR Ethernet: allocation failed\n");
        thread_terminate(current_thread());
        return;
    }
    memset(obj, 0, sizeof(BaldurEthObj));

    typedef void (*C2Fn)(void *, const OSMetaClass *);
    C2Fn c2 = reinterpret_cast<C2Fn>(
        ptrauth_sign_unauthenticated((void *)c2Addr, ptrauth_key_function_pointer, 0));
    c2(obj, gEthMeta);

    void *signedVptr = ptrauth_sign_unauthenticated(
        (void *)gAdoptedVtable,
        ptrauth_key_cxx_vtable_pointer,
        ptrauth_blend_discriminator((void *)obj, kMetaClassBaseDiversity));
    memcpy(obj, &signedVptr, sizeof(signedVptr));

    IOService *resources = IOService::getResourceService();
    for (unsigned tries = 0; !resources && tries < 50; ++tries) {
        IOSleep(100);
        resources = IOService::getResourceService();
    }
    if (!resources) {
        printf("BALDUR Ethernet: IOResources unavailable\n");
        thread_terminate(current_thread());
        return;
    }

    IOService *svc = reinterpret_cast<IOService *>(obj);
    if (!svc->init()) {
        printf("BALDUR Ethernet: init failed\n");
        thread_terminate(current_thread());
        return;
    }
    svc->setName("BaldurEthernet");
    if (!svc->attach(resources)) {
        printf("BALDUR Ethernet: attach(IOResources) failed\n");
        thread_terminate(current_thread());
        return;
    }
    if (!svc->start(resources)) {
        printf("BALDUR Ethernet: start failed\n");
        svc->detach(resources);
        thread_terminate(current_thread());
        return;
    }
    __atomic_store_n(&gActiveController, obj, __ATOMIC_RELEASE);
    attachWifiFilterIfReady(obj);
    svc->registerService();
    printf("BALDUR Ethernet: registered en0 controller (%p, wifi=%u)\n",
           (void *)obj, (unsigned)obj->wifiMode);
    thread_terminate(current_thread());
}

}  // namespace

extern "C" int baldur_eth_wifi_attach(int (*tx_cb)(void *), void **out_ifnet, unsigned char out_mac[6])
{
    if (!tx_cb || !out_ifnet) {
        return EINVAL;
    }
    if (!gWifiModeEnabled) {
        return ENODEV;
    }
    /* Wait briefly if BaldurEthernet's en0 worker is still finishing BSD attach. */
    BaldurEthObj *obj = nullptr;
    ifnet_t ifp = nullptr;
    for (unsigned i = 0; i < 100u; ++i) {
        obj = __atomic_load_n(&gActiveController, __ATOMIC_ACQUIRE);
        ifp = __atomic_load_n(&gEn0Ifnet, __ATOMIC_ACQUIRE);
        if (obj && ifp) {
            break;
        }
        IOSleep(50);
    }
    if (!obj || !ifp) {
        return EAGAIN;
    }
    __atomic_store_n(&gWifiLinkUp, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifiTxCb, tx_cb, __ATOMIC_RELEASE);
    if (obj->enabled) {
        applyLinkStatus(obj, false);
    }
    *out_ifnet = (void *)ifp;
    if (out_mac) {
        memcpy(out_mac, obj->mac, 6);
    }
    printf("BALDUR Ethernet: PeachNet Wi-Fi backend bound to en0 (%p)\n", (void *)ifp);
    return 0;
}

extern "C" void baldur_eth_wifi_link(unsigned up)
{
    const uint32_t want = up ? 1u : 0u;
    __atomic_store_n(&gWifiLinkUp, want, __ATOMIC_RELEASE);
    BaldurEthObj *obj = __atomic_load_n(&gActiveController, __ATOMIC_ACQUIRE);
    if (obj && obj->wifiMode && obj->enabled) {
        applyLinkStatus(obj, want != 0u);
    }
}

extern "C" void baldur_ethernet_probe(void)
{
    uint32_t enabled = 1;
    if (PE_parse_boot_argn("en0", &enabled, sizeof(enabled)) && enabled == 0) {
        printf("BALDUR Ethernet: disabled by en0=0\n");
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(ethernetWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("BALDUR Ethernet: worker started\n");
    } else {
        printf("BALDUR Ethernet: worker spawn failed\n");
    }
}
