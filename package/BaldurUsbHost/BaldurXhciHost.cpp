// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR (TB323FU / SM8850P) runtime-adopted AppleUSBXHCI subclass ("BaldurXhciHost"):
// Zero AppleUSBXHCI link symbols (compatible with static kernel archive + XnuPrelink).
//
// Adopts the live prelinked com.apple.driver.usb.AppleUSBXHCI metaclass & vtable
// (extracted at build time from the pinned 26C5035r IPSW kernelcache) and installs
// the 4 overrides required by SM8850P DWC3 xHCI:
//   - getMetaClass      -> runtime OSMetaClass ("BaldurXhciHost")
//   - defaultPowerState -> 3 (always on)
//   - regRead64         -> two 32-bit loads, low word then high word
//   - regWrite64        -> two 32-bit stores, high word first + dsb sy (write-64-hi-lo-quirk)
#include <IOKit/IOLib.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>

#include "BaldurXhciSlots.h"

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1; /* "_ZTV15OSMetaClassBase" */

uint64_t gReads = 0;
uint64_t gWrites = 0;

const OSMetaClass *gXhciMeta = nullptr;
uintptr_t gXhciC2Addr = 0;
uint64_t gAdoptedXhciVtable[BALDUR_XHCI_SLOT_COUNT];
uint32_t gXhciRegistered = 0;

bool canonicalKernelVa(uintptr_t addr)
{
    return (addr >> 48) == 0xffffull && (addr & 1u) == 0;
}

bool interruptsOn(void)
{
    uint64_t daif = 0;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    return (daif & (1u << 7)) == 0;
}

uint32_t mmioRead32(const void *base, uint32_t offset)
{
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + offset;
    uint32_t val = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

void mmioWrite32(void *base, uint32_t offset, uint32_t val)
{
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + offset;
    __asm__ volatile("str %w0, [%1]" : : "r"(val), "r"(addr) : "memory");
}

void installXhciOverride(unsigned slot, void *fn)
{
    const uint16_t div = baldur_xhci_slot_diversity[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&gAdoptedXhciVtable[slot], div));
    gAdoptedXhciVtable[slot] = (uint64_t)(uintptr_t)signedPtr;
}

const OSMetaClass *xhci_getMetaClass(const void *)
{
    return gXhciMeta;
}

uint32_t xhci_defaultPowerState(void *)
{
    return 3u;
}

uint64_t xhci_regRead64(void *, void *base, uint32_t offset)
{
    const uint32_t low = mmioRead32(base, offset);
    const uint32_t high = mmioRead32(base, offset + 4u);
    const uint64_t val = (uint64_t)low | ((uint64_t)high << 32);
    const uint64_t n = __atomic_add_fetch(&gReads, 1u, __ATOMIC_RELAXED);
    if (n <= 8u && interruptsOn()) {
        IOLog("BaldurXhciHost: read64 #%llu base=%p +%#x = %#llx\n",
              (unsigned long long)n, base, offset, (unsigned long long)val);
    }
    return val;
}

void xhci_regWrite64(void *, void *base, uint32_t offset, uint64_t value)
{
    const uint32_t high = (uint32_t)(value >> 32);
    const uint32_t low = (uint32_t)value;
    mmioWrite32(base, offset + 4u, high);
    __asm__ volatile("dsb sy" ::: "memory");
    mmioWrite32(base, offset, low);
    __asm__ volatile("dsb sy" ::: "memory");
    const uint64_t n = __atomic_add_fetch(&gWrites, 1u, __ATOMIC_RELAXED);
    if (n <= 8u && interruptsOn()) {
        IOLog("BaldurXhciHost: write64 #%llu base=%p +%#x = %#llx (hi=%#x lo=%#x)\n",
              (unsigned long long)n, base, offset, (unsigned long long)value, high, low);
    }
}

class AdoptedXhciMetaClass final : public OSMetaClass {
public:
    static void *operator new(size_t, void *p) noexcept { return p; }
    AdoptedXhciMetaClass(const char *name, const OSMetaClass *superClass, unsigned int size)
        : OSMetaClass(name, superClass, size) {}
    OSObject *alloc() const override
    {
        void *mem = OSObject::operator new(BALDUR_XHCI_INSTANCE_SIZE);
        if (!mem) {
            return nullptr;
        }
        memset(mem, 0, BALDUR_XHCI_INSTANCE_SIZE);
        typedef void (*C2Fn)(void *, const OSMetaClass *);
        C2Fn c2 = reinterpret_cast<C2Fn>(
            ptrauth_sign_unauthenticated((void *)gXhciC2Addr, ptrauth_key_function_pointer, 0));
        c2(mem, gXhciMeta);
        void *signedVptr = ptrauth_sign_unauthenticated(
            (void *)gAdoptedXhciVtable,
            ptrauth_key_cxx_vtable_pointer,
            ptrauth_blend_discriminator(mem, kMetaClassBaseDiversity));
        memcpy(mem, &signedVptr, sizeof(signedVptr));
        return reinterpret_cast<OSObject *>(mem);
    }
};

alignas(AdoptedXhciMetaClass) unsigned char gXhciMetaStorage[sizeof(AdoptedXhciMetaClass)];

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

}  // namespace

extern "C" bool baldur_xhcihost_register(void)
{
    if (__atomic_load_n(&gXhciRegistered, __ATOMIC_ACQUIRE)) {
        return true;
    }

    const OSMetaClass *baseMeta = findMetaClass("AppleUSBXHCI");
    if (!baseMeta) {
        const OSReturn rc = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
        printf("BALDUR XhciHost: load AppleUSBXHCI rc=%#x\n", rc);
        baseMeta = findMetaClass("AppleUSBXHCI");
    }
    if (!baseMeta) {
        printf("BALDUR XhciHost: AppleUSBXHCI metaclass missing\n");
        return false;
    }

    const unsigned int instSize = baseMeta->getClassSize();
    if (instSize != BALDUR_XHCI_INSTANCE_SIZE) {
        printf("BALDUR XhciHost: instance size mismatch got=0x%x want=0x%x\n",
               instSize, (unsigned)BALDUR_XHCI_INSTANCE_SIZE);
        return false;
    }

    const uintptr_t slide = (uintptr_t)baseMeta - BALDUR_XHCI_METACLASS_VA;
    if ((slide & 0x3fffull) != 0) {
        printf("BALDUR XhciHost: unaligned slide %llx\n", (unsigned long long)slide);
        return false;
    }

    const uintptr_t liveVtableAddr = BALDUR_XHCI_VTABLE_VA + slide;
    const uintptr_t c2Addr = BALDUR_XHCI_C2_VA + slide;
    if (!canonicalKernelVa(liveVtableAddr) || (liveVtableAddr & 7u) != 0 ||
        !canonicalKernelVa(c2Addr) || (c2Addr & 3u) != 0) {
        printf("BALDUR XhciHost: invalid vtable=%p or c2=%p\n",
               (void *)liveVtableAddr, (void *)c2Addr);
        return false;
    }

    uint32_t c2Prologue = 0;
    memcpy(&c2Prologue, (const void *)c2Addr, sizeof(c2Prologue));
    if (c2Prologue == 0u || c2Prologue == 0xffffffffu) {
        printf("BALDUR XhciHost: C2 prologue invalid (%08x) at %p\n", c2Prologue, (void *)c2Addr);
        return false;
    }

    const volatile uint64_t *liveVtable = (const volatile uint64_t *)liveVtableAddr;
    for (unsigned s = 0; s < BALDUR_XHCI_SLOT_COUNT; ++s) {
        const uintptr_t target = (uintptr_t)ptrauth_strip(
            (void *)(uintptr_t)liveVtable[s], ptrauth_key_function_pointer);
        if (!canonicalKernelVa(target) || (target & 3u) != 0) {
            printf("BALDUR XhciHost: live vtable slot %u invalid (%p)\n", s, (void *)target);
            return false;
        }
    }

    gXhciC2Addr = c2Addr;
    for (unsigned s = 0; s < BALDUR_XHCI_SLOT_COUNT; ++s) {
        const uint16_t div = baldur_xhci_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveVtable[s],
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedXhciVtable[s], div));
        gAdoptedXhciVtable[s] = (uint64_t)(uintptr_t)resigned;
    }

    installXhciOverride(BALDUR_XHCI_SLOT_GET_METACLASS,  (void *)&xhci_getMetaClass);
    installXhciOverride(BALDUR_XHCI_SLOT_DEFAULT_POWER,  (void *)&xhci_defaultPowerState);
    installXhciOverride(BALDUR_XHCI_SLOT_REG_READ64,     (void *)&xhci_regRead64);
    installXhciOverride(BALDUR_XHCI_SLOT_REG_WRITE64,    (void *)&xhci_regWrite64);

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!modHandle) {
        printf("BALDUR XhciHost: preModLoad failed\n");
        return false;
    }
    gXhciMeta = new (gXhciMetaStorage) AdoptedXhciMetaClass(
        "BaldurXhciHost", baseMeta, (unsigned int)BALDUR_XHCI_INSTANCE_SIZE);
    const OSReturn postRc = OSMetaClass::postModLoad(modHandle);
    if (postRc != kOSReturnSuccess) {
        printf("BALDUR XhciHost: postModLoad failed %x\n", postRc);
        return false;
    }

    __atomic_store_n(&gXhciRegistered, 1u, __ATOMIC_RELEASE);
    printf("BALDUR XhciHost: BaldurXhciHost adopted AppleUSBXHCI (%u slots, size=0x%x, slide=%llx)\n",
           (unsigned)BALDUR_XHCI_SLOT_COUNT, instSize, (unsigned long long)slide);
    return true;
}
