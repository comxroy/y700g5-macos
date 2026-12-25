// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR macOS 27 GopFramebuffer observation and surface hooks (pl21).
//
// NativeLegacyDisplay.cpp calls these as plain C hooks. On iPadOS they came from
// the reference device's probe unit and from the family's own helpers; the macOS 27
// family helpers are prelinked kext functions this board cannot bind by address, so
// the IOSurface accessors are decoded from the reviewed 26C5035r stubs (six leaf
// loads: descriptor 0x30, width 0x58, height 0x60, stride 0x68, format 0x80,
// planes 0x98).
//
// pl47 turns the IOAV, vsync, refresh and swap-info hooks from no-ops into calls
// into the *live* IOAVFamily / IOMobileFramebufferLegacy code. Every target is
// derived from the runtime image itself (live metaclass minus the fixture VA) and
// checked before use, so a fileset that moves the code degrades to the pl46
// down-grade instead of trapping.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSet.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include "GopDisplayTraits.h"

namespace {
/* IOMobileFramebufferLegacy instance +0x2380 (26C5035r): the word
 * set_hotPlug_state_gated() stores and get_digital_out_state_gated() reads. */
constexpr unsigned kLegacyHotPlugState = 0x2380;

volatile uint64_t gFrames;
volatile uint64_t gTransfers;
volatile uint64_t gRetirements;
volatile uint64_t gVsyncSends;
volatile uint64_t gVsyncDelivered;
volatile uint64_t gHotplugSends;
volatile uint64_t gSwapInfoSends;
volatile uint64_t gSwapInfoDelivered;
volatile uint64_t gIoavRequests;
volatile uint64_t gIoavTimings;
volatile uint64_t gIoavColors;
volatile uint64_t gRejectedSurfaces;
volatile uint64_t gClientEntries;
volatile uint64_t gGuardHits;

/* pl52: one-shot latches. Every hook below fires hundreds of times per second
 * once the compositor is live, so each of the first occurrences prints once and
 * the totals are read back through the CDC "disp" verb instead. */
bool gClientLogged;
bool gClientObservedLogged;
bool gModeLogged[7];
bool gAcceptLogged;
bool gRejectLogged;
bool gSurfaceLogged;
bool gTransferOkLogged;
bool gTransferFailLogged;
bool gFrameLogged;
bool gRetireLogged;
uint32_t gSwapStagesSeen;

/* Relative positions in thousandths of the active image. Keep samples outside
 * the password field and report counts, never pixel values or addresses. */
struct PixelSampleRegion {
    const char *name;
    uint16_t left, right, top, bottom;
};
constexpr PixelSampleRegion kPixelSampleRegions[] = {
    {"upper-center", 420, 580, 70, 280},
    {"menu-right", 850, 985, 4, 19},
    {"center", 400, 600, 325, 420},
    {"background", 50, 180, 320, 820},
};
constexpr unsigned kPixelSampleGrid = 4;
constexpr unsigned kPixelSamplesPerRegion = kPixelSampleGrid * kPixelSampleGrid;
constexpr unsigned kPixelSampleRegionCount = sizeof(kPixelSampleRegions) / sizeof(*kPixelSampleRegions);
constexpr unsigned kPixelSampleCount = kPixelSampleRegionCount * kPixelSamplesPerRegion;
struct PixelSampleCounts {
    unsigned sourceBlack, scanoutBlack, sourceGreen, scanoutGreen;
    unsigned sourceChanged, scanoutMismatch;
};
struct PixelSampleResult {
    uint64_t frame, timeUs, sourceStride, sourceOffset, scanoutStride;
    uint32_t format, width, height;
    PixelSampleCounts counts[kPixelSampleRegionCount];
};
uint32_t gPixelSampleEnabled;
uint64_t gPixelSampleFrame;
uint32_t gPixelSampleLocked;
PixelSampleResult gPixelSampleResult;
uint64_t gPixelSampleReports;
uint64_t gPixelSampleChangedFrames;
uint64_t gPixelSampleMismatchFrames;

bool pixelSampleLayout(const volatile void *address, uint64_t length, uint64_t stride,
                       uint32_t width, uint32_t height)
{
    const uint64_t rowBytes = uint64_t(width) * sizeof(uint32_t);
    return address && width && height && rowBytes <= length && rowBytes <= stride &&
           height - 1 <= (length - rowBytes) / stride && length <= UINTPTR_MAX - uintptr_t(address);
}

void pixelSamplePoint(unsigned region, unsigned point, uint32_t width, uint32_t height,
                      uint64_t &x, uint64_t &y)
{
    const auto &r = kPixelSampleRegions[region];
    const unsigned column = point % kPixelSampleGrid;
    const unsigned row = point / kPixelSampleGrid;
    x = uint64_t(width) * (r.left + (r.right - r.left) * column / (kPixelSampleGrid - 1)) / 1000;
    y = uint64_t(height) * (r.top + (r.bottom - r.top) * row / (kPixelSampleGrid - 1)) / 1000;
}

bool pixelSampleBlack(uint32_t pixel)
{
    return (pixel & 0x00f8f8f8u) == 0;
}

bool pixelSampleGreen(uint32_t pixel)
{
    const unsigned red = (pixel >> 16) & 0xff;
    const unsigned green = (pixel >> 8) & 0xff;
    const unsigned blue = pixel & 0xff;
    return green >= 32 && green > red + 16 && green > blue + 16;
}

bool lockPixelSampleResult()
{
    return !__atomic_exchange_n(&gPixelSampleLocked, 1, __ATOMIC_ACQUIRE);
}

void unlockPixelSampleResult()
{
    __atomic_store_n(&gPixelSampleLocked, 0, __ATOMIC_RELEASE);
}

constexpr unsigned kFrameWidth = 120;
constexpr unsigned kFrameHeight = 75;
enum FrameState : uint32_t { kFrameIdle, kFrameArmed, kFrameCapturing, kFrameReady };
uint32_t gFrameState;
uint32_t gFrameCommandLock;
struct FrameCapture {
    uint64_t timeUs;
    uint32_t id, format, width, height;
    uint16_t source[kFrameHeight][kFrameWidth];
    uint16_t scanout[kFrameHeight][kFrameWidth];
};
// Owned by the kernel-lifetime GOP service, allocated only by the first arm.
FrameCapture *gFrameCapture;

bool frameCaptureRequested()
{
    uint32_t requested = 0;
    return PE_parse_boot_argn("baldur-gop-frame", &requested, sizeof(requested)) && requested == 1;
}

template <typename ReadPixel>
void frameThumbnail(uint16_t (&image)[kFrameHeight][kFrameWidth], uint32_t width, uint32_t height,
                    uint64_t stride, ReadPixel readPixel)
{
    for (unsigned y = 0; y < kFrameHeight; ++y) {
        const uint64_t rowOffset = ((2u * y + 1u) * uint64_t(height) / (2u * kFrameHeight)) * stride;
        for (unsigned x = 0; x < kFrameWidth; ++x) {
            const uint64_t offset = rowOffset + ((2u * x + 1u) * uint64_t(width) / (2u * kFrameWidth)) * 4u;
            const uint32_t pixel = readPixel(offset);
            image[y][x] = uint16_t(((pixel >> 8) & 0xf800u) | ((pixel >> 5) & 0x07e0u) | ((pixel >> 3) & 0x001fu));
        }
    }
}

bool frameReadNumber(const char *&arg, uint32_t &value)
{
    if (*arg < '0' || *arg > '9') return false;
    value = 0;
    do {
        const uint32_t digit = *arg++ - '0';
        if (value > (UINT32_MAX - digit) / 10u) return false;
        value = value * 10u + digit;
    } while (*arg >= '0' && *arg <= '9');
    return true;
}

bool frameReadArgs(const char *arg, uint32_t &id, bool &scanout, uint32_t &row)
{
    if (strncmp(arg, "read ", 5) != 0) return false;
    arg += 5;
    if (!frameReadNumber(arg, id) || *arg++ != ' ') return false;
    scanout = strncmp(arg, "dst ", 4) == 0;
    if (!scanout && strncmp(arg, "src ", 4) != 0) return false;
    arg += 4;
    return frameReadNumber(arg, row) && *arg == '\0' && row < kFrameHeight;
}

void frameCommandError(void (*emit)(const char *, size_t), const char *reason)
{
    char line[80];
    const int bytes = snprintf(line, sizeof(line), "BALDUR FRAME error reason=%s\n", reason);
    if (bytes > 0 && size_t(bytes) < sizeof(line)) emit(line, size_t(bytes));
}

/* The swap lifecycle counters live in the generated NativeLegacyDisplay
 * translation unit (extern "C" globals, so the same link unit resolves them):
 *   native_legacy_swapstat[0..15]  validated, kicks, in-flight, not-ready,
 *                                  no-head, latch-busy, fence waits, copies,
 *                                  blank frames, flips, latches, retires,
 *                                  slow (us), longest (us), total (us), depth
 *   native_legacy_formats[0..9]    'BGRA', '&BGA', 'RGhA', refused, last refused
 *                                  format, direct flips, GPU 8-bit, GPU half,
 *                                  CPU 8-bit, CPU half
 *   native_legacy_direct[0..13]    flips, mapped, map failures, slow latches,
 *                                  longest (us), total (us), released, copies,
 *                                  boot flips, GPU waits, wait total (us),
 *                                  longest wait (us), waits >= 250 ms, >= 8 ms
 *   native_legacy_surfaces[0..13]  distinct surfaces, swaps checked, then
 *                                  allocation/segments/largest for the first four
 * The definitions live in the generated NativeLegacyDisplay translation unit and
 * are declared at file scope below, outside this unnamed namespace: an extern
 * declaration inside an unnamed namespace would acquire internal linkage. */

uintptr_t surfaceField(OSObject *surface, unsigned offset, unsigned width)
{
    uintptr_t value = 0;
    if (!surface) {
        return 0;
    }
    memcpy(&value, (const unsigned char *)surface + offset, width);
    return value;
}

/* ---- pl47: live IOAVFamily element construction ----------------------------
 *
 * NativeLegacyDisplay::publishDisplayAttributes() builds the timing and colour
 * elements macOS reads the display mode from, and publishes "DisplayAttributes"
 * only when both exist. pl46 left both hooks returning nullptr, which is exactly
 * the "display attributes not published" line on COM5.
 *
 * 26C5035r evidence (prelinked IOAVFamily, disassembled from the pl45b image;
 * the fixture addresses below are that image minus its 0xf00000000 image-base
 * difference from the reviewed ABI fixture):
 *
 *   IOAVVideoTimingElement::withData (0xfffffe000a7e8d68) allocates through
 *   gMetaClass.alloc and then calls initWithData through the *live* vtable:
 *     ldr x16,[x0]            ; object vptr, pacda/0xcda1
 *     add x16,x16,#0x170      ; address-point offset
 *     ldr x8,[x16]
 *     blraa x8,x16(0xf722)
 *   i.e. initWithData is virtual at address-point offset 0x170 with slot
 *   diversity 0xf722, so the live table of the allocated object is authoritative.
 *   setColorElements is virtual at address-point offset 0x1a0 with diversity
 *   0x828c (it retains the array into +0x70 and prunes the element IDs).
 *
 *   IOAVVideoColorElement::withCapabilities (0xfffffe000a7e80c0) is NOT virtual:
 *   the 61-word colour vtable (__ZTV21IOAVVideoColorElement .. +0x1e8) contains
 *   neither it nor its initWithData, and the function itself builds an
 *   IOAVVideoColorData on the stack and calls withData/initWithData directly.
 *   It is therefore called at its live text address, after checking the arm64e
 *   prologue, and the returned object's vptr is checked against the live colour
 *   table before it is handed to the display.
 *
 * The slide comes from the two IOAV metaclasses (their fixture addresses are in
 * __DATA, which XnuPrelink does not move): live - fixture must agree for both
 * classes and be page aligned. Nothing here is called unless that holds. */
constexpr uintptr_t kIoavTimingMetaClassFixture = 0xfffffe000cc1c3d8ull;
constexpr uintptr_t kIoavColorMetaClassFixture = 0xfffffe000cc1c3b0ull;
constexpr uintptr_t kIoavTimingVtableFixture = 0xfffffe00084fd1c0ull;
constexpr uintptr_t kIoavColorVtableFixture = 0xfffffe00084fcec0ull;
constexpr uintptr_t kIoavColorFactoryFixture = 0xfffffe000a7e80c0ull;
constexpr uintptr_t kIoavTimingInitWithDataSlot = 0x170;
constexpr uint16_t kIoavTimingInitWithDataDiversity = 0xf722;
constexpr uintptr_t kIoavTimingSetColorElementsSlot = 0x1a0;
constexpr uint16_t kIoavTimingSetColorElementsDiversity = 0x828c;
constexpr uint16_t kMetaClassBaseDiversity = 0xcda1; /* "_ZTV15OSMetaClassBase" */

/* IOMobileFramebufferLegacy 26C5035r senders, same fixture base:
 *   swap_notify_dispatch_gated(self, timestamp, continuous host time, interval)
 *     sends the six-word display-refresh message to the clients queued at +0x2078;
 *     without it the render server never sees a vblank.
 *   setDisplayRefreshProperties(self) publishes IOMFBDisplayRefresh; without it
 *     WindowServer falls back to its own 1/60 s heartbeat.
 *   swap_info_notify_dispatch(self, SwapInfoBlob *) forwards swap statistics. */
constexpr uintptr_t kLegacySwapNotifyDispatchFixture = 0xfffffe000ac2e678ull;
constexpr uintptr_t kLegacyRefreshPropertiesFixture = 0xfffffe000ac329d0ull;
constexpr uintptr_t kLegacySwapInfoDispatchFixture = 0xfffffe000ac2e844ull;
constexpr unsigned kLegacyNotifyObjectOffset = 0x2108;

bool gIoavProbed;
bool gIoavReady;
bool gIoavSlideValid;
uintptr_t gIoavSlide;
bool gVsyncLogged;
bool gRefreshLogged;
bool gSwapInfoLogged;

const OSMetaClass *ioavMetaClass(const char *className)
{
    const OSSymbol *symbol = OSSymbol::withCString(className);
    if (!symbol) {
        return nullptr;
    }
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(symbol);
    symbol->release();
    return meta;
}

/* A PAC-stripped or plain live address of this image: canonical kernel VA. */
bool ioavCanonical(uintptr_t address)
{
    return (address >> 48) == 0xffffull && (address & 1u) == 0;
}

/* Every target below starts with `bti c` (0xd503245f) in 26C5035r. Requiring it
 * proves the computed address is a function entry and not a data word. */
bool ioavTextLooksLive(uintptr_t address)
{
    if (!ioavCanonical(address) || (address & 3u) != 0) {
        return false;
    }
    uint32_t word = 0;
    memcpy(&word, (const void *)address, sizeof(word));
    return word == 0xd503245fu;
}

bool ioavPrepare(void)
{
    if (gIoavProbed) {
        return gIoavReady;
    }
    gIoavProbed = true;
    OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAVFamily");
    const OSMetaClass *timing = ioavMetaClass("IOAVVideoTimingElement");
    const OSMetaClass *color = ioavMetaClass("IOAVVideoColorElement");
    printf("BALDUR GopDisplay: IOAV load=%x meta timing=%p color=%p\n",
           loaded, (void *)timing, (void *)color);
    if (!timing || !color) {
        return false;
    }
    uintptr_t timingAddress = (uintptr_t)timing;
    uintptr_t colorAddress = (uintptr_t)color;
    if (!ioavCanonical(timingAddress) || !ioavCanonical(colorAddress)) {
        printf("BALDUR GopDisplay: IOAV metaclass outside the kernel image, attributes stay unpublished\n");
        return false;
    }
    uintptr_t timingSlide = timingAddress - kIoavTimingMetaClassFixture;
    uintptr_t colorSlide = colorAddress - kIoavColorMetaClassFixture;
    if (timingSlide != colorSlide || (timingSlide & 0x3fffull) != 0 ||
        timingSlide > 0x100000000000ull) {
        printf("BALDUR GopDisplay: IOAV slide mismatch %llx/%llx, attributes stay unpublished\n",
               (unsigned long long)timingSlide, (unsigned long long)colorSlide);
        return false;
    }
    gIoavSlide = timingSlide;
    gIoavSlideValid = true;
    gIoavReady = true;
    printf("BALDUR GopDisplay: IOAV slide=%llx\n", (unsigned long long)gIoavSlide);
    return true;
}

/* Authenticate the object's vptr exactly as the family does: ASDA key, address
 * discrimination on `this`, root discriminator 0xcda1. The strip first rejects a
 * word that is not a kernel pointer without authenticating it. */
uintptr_t ioavObjectVtable(OSObject *object)
{
    uintptr_t raw = 0;
    memcpy(&raw, (const void *)object, sizeof(raw));
    uintptr_t stripped = (uintptr_t)ptrauth_strip((void *)raw, ptrauth_key_cxx_vtable_pointer);
    if (!ioavCanonical(stripped) || (stripped & 7u) != 0) {
        return 0;
    }
    uintptr_t vtable = (uintptr_t)ptrauth_auth_data((void *)raw, ptrauth_key_cxx_vtable_pointer,
                                                    ptrauth_blend_discriminator(object, kMetaClassBaseDiversity));
    /* AUTDA of a word signed with another modifier returns a corrupted pointer
     * rather than trapping; the authenticated value must equal the stripped one. */
    if (vtable != stripped) {
        return 0;
    }
    return vtable;
}

/* One live virtual entry: signed with the slot's own address + diversity, then
 * re-signed for this call (the pattern proven in pl45b). */
template <typename Fn>
Fn ioavEntry(uintptr_t vtable, uintptr_t offset, uint16_t diversity)
{
    const volatile uint64_t *slot = (const volatile uint64_t *)(vtable + offset);
    uintptr_t signedEntry = (uintptr_t)slot[0];
    uintptr_t target = (uintptr_t)ptrauth_strip((void *)signedEntry, ptrauth_key_function_pointer);
    if (!ioavCanonical(target) || (target & 3u) != 0) {
        return nullptr;
    }
    void *entry = ptrauth_auth_and_resign((void *)signedEntry, ptrauth_key_function_pointer,
                                          ptrauth_blend_discriminator((void *)(uintptr_t)slot, diversity),
                                          ptrauth_key_function_pointer, 0);
    if ((uintptr_t)ptrauth_strip(entry, ptrauth_key_function_pointer) != target) {
        return nullptr;
    }
    return (Fn)(uintptr_t)entry;
}

template <typename Fn>
Fn legacyFamilyFunction(uintptr_t fixtureAddress)
{
    if (!ioavPrepare() || !gIoavSlideValid) {
        return nullptr;
    }
    uintptr_t address = fixtureAddress + gIoavSlide;
    if (!ioavTextLooksLive(address)) {
        return nullptr;
    }
    return reinterpret_cast<Fn>(
        ptrauth_sign_unauthenticated(reinterpret_cast<void *>(address),
                                     ptrauth_key_function_pointer, 0));
}
}  // namespace

/* Swap lifecycle counters owned by the generated NativeLegacyDisplay object.
 * extern "C" at file scope, because the definitions are extern "C" globals in
 * that translation unit. */
extern "C" {
extern volatile uint32_t native_legacy_swapstat[16];
extern volatile uint32_t native_legacy_formats[10];
extern volatile uint32_t native_legacy_direct[14];
extern volatile uint32_t native_legacy_surfaces[14];
}

extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot, void *object, void *returnAddress)
{
    gGuardHits = gGuardHits + 1;
    panic("BALDUR GopDisplay: unowned IOMobileFramebufferLegacy slot %u entered (object %p, caller %p); "
          "the live vtable was not adopted", slot, object, returnAddress);
}

extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *surface)
{
    return (IOMemoryDescriptor *)surfaceField(surface, BALDUR_GOP_SURFACE_DESCRIPTOR,
                                              BALDUR_GOP_SURFACE_DESCRIPTOR_WIDTH);
}

extern "C" uint64_t native_legacy_surface_width(OSObject *surface)
{
    return surfaceField(surface, BALDUR_GOP_SURFACE_WIDTH, BALDUR_GOP_SURFACE_WIDTH_WIDTH);
}

extern "C" uint64_t native_legacy_surface_height(OSObject *surface)
{
    return surfaceField(surface, BALDUR_GOP_SURFACE_HEIGHT, BALDUR_GOP_SURFACE_HEIGHT_WIDTH);
}

extern "C" uint64_t native_legacy_surface_stride(OSObject *surface)
{
    uint64_t stride = surfaceField(surface, BALDUR_GOP_SURFACE_STRIDE, BALDUR_GOP_SURFACE_STRIDE_WIDTH);
    uint32_t planeCount = (uint32_t)surfaceField(surface, BALDUR_GOP_SURFACE_PLANES, BALDUR_GOP_SURFACE_PLANES_WIDTH);
    if (surface && planeCount >= 1) {
        /* 26C5035r IOSurface plane table at +0x180 (count at +0x188), 56-byte
         * entries. The entry layout was resolved symbol-for-symbol from the
         * pl92 prelinked kernel's IOSurface accessors (each loads one entry
         * word and falls back to the legacy surface field for plane 0):
         *   +0x00 getPlaneWidth        +0x08 getPlaneHeight
         *   +0x10 getPlaneBase         <- kIOSurfacePlaneBase, the baseOffset
         *   +0x18 getPlaneOffset       <- kIOSurfacePlaneOffset (secondary)
         *   +0x20 getPlaneBytesPerRow  <- the real row stride (12800)
         *   +0x28 getPlaneSize         <- kIOSurfacePlaneSize, planeAllocSize
         *   +0x30 getPlaneBytesPerElement (u16)
         * pl93-5g-srgb logged plane0_offset=26279936 because +0x28 was read as
         * the offset; that word is getPlaneSize (the allocation size), NOT the
         * baseOffset. The baseOffset is +0x10 (getPlaneBase). +0x68 on the
         * surface itself holds the pixel width (3200), so the plane table's
         * +0x20 (12800) is the stride scanout must use. */
        uintptr_t planes = surfaceField(surface, 0x180u, 8u);
        uint32_t allocCount = (uint32_t)surfaceField(surface, 0x188u, 4u);
        if (planes && (planes >> 48) == 0xffffull && allocCount >= 1) {
            const unsigned char *plane0 = (const unsigned char *)planes;
            uint64_t planeStride = 0;   /* +0x20 getPlaneBytesPerRow */
            uint64_t planeBase = 0;     /* +0x10 getPlaneBase == baseOffset */
            memcpy(&planeStride, plane0 + 0x20u, sizeof(planeStride));
            memcpy(&planeBase, plane0 + 0x10u, sizeof(planeBase));
            static bool logged = false;
            if (!logged) {
                logged = true;
                /* One-shot dump of every 64-bit word of plane[0] so the exact
                 * baseOffset is confirmed on hardware, not inferred. */
                uint64_t w[7] = {};
                for (unsigned i = 0; i < 7; ++i) {
                    memcpy(&w[i], plane0 + i * 8u, sizeof(w[i]));
                }
                printf("BALDUR GopDisplay: plane0 words +00=%llu +08=%llu +10=%llu "
                       "+18=%llu +20=%llu +28=%llu +30=%llu\n",
                       (unsigned long long)w[0], (unsigned long long)w[1],
                       (unsigned long long)w[2], (unsigned long long)w[3],
                       (unsigned long long)w[4], (unsigned long long)w[5],
                       (unsigned long long)w[6]);
                printf("BALDUR GopDisplay: planar stride raw=%llu plane0_stride=%llu "
                       "plane0_baseOffset=%llu plane0_size=%llu\n",
                       (unsigned long long)stride, (unsigned long long)planeStride,
                       (unsigned long long)planeBase, (unsigned long long)w[5]);
            }
            if (planeStride > stride) {
                stride = planeStride;
            }
        }
    }
    return stride;
}

extern "C" uint64_t native_legacy_surface_base_offset(OSObject *surface)
{
    const uint32_t planeCount = (uint32_t)surfaceField(
        surface, BALDUR_GOP_SURFACE_PLANES, BALDUR_GOP_SURFACE_PLANES_WIDTH);

    if (!surface || planeCount == 0u) return 0;
    const uintptr_t planes = surfaceField(surface, 0x180u, 8u);
    const uint32_t allocCount = (uint32_t)surfaceField(surface, 0x188u, 4u);
    if (!planes || (planes >> 48) != 0xffffull || allocCount == 0u) return UINT64_MAX;

    uint64_t baseOffset = 0;
    memcpy(&baseOffset, (const unsigned char *)planes + 0x10u, sizeof(baseOffset));
    return baseOffset;
}

extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface)
{
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
    return memory ? (uint64_t)memory->getLength() : 0;
}

extern "C" uint32_t native_legacy_surface_format(OSObject *surface)
{
    return (uint32_t)surfaceField(surface, BALDUR_GOP_SURFACE_FORMAT, BALDUR_GOP_SURFACE_FORMAT_WIDTH);
}

extern "C" uint32_t native_legacy_surface_planes(OSObject *surface)
{
    return (uint32_t)surfaceField(surface, BALDUR_GOP_SURFACE_PLANES, BALDUR_GOP_SURFACE_PLANES_WIDTH);
}

extern "C" __attribute__((weak)) bool baldur_backlight_power(bool on)
{
    (void)on;
    return false;
}

namespace {
volatile uintptr_t gBootScanoutVa = 0;
uint64_t gBootScanoutBytes = 0;
volatile uint32_t gSoftBlank = 0;
}

extern "C" int baldur_gop_nosleep_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        uint32_t v = 1u;
        PE_parse_boot_argn("baldur-gop-nosleep", &v, sizeof(v));
        cached = (v != 0u) ? 1 : 0;
    }
    return cached;
}

extern "C" int baldur_gop_is_soft_blank(void)
{
    return __atomic_load_n(&gSoftBlank, __ATOMIC_ACQUIRE) != 0u ? 1 : 0;
}

extern "C" void baldur_gop_blank_now(void);
extern "C" void baldur_backlight_set_blank(int blank) __attribute__((weak_import));

extern "C" void baldur_gop_set_soft_blank(int blank)
{
    const uint32_t want = blank ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&gSoftBlank, want, __ATOMIC_ACQ_REL);
    if (want) {
        baldur_gop_blank_now();
    }
    if (&baldur_backlight_set_blank != nullptr) {
        baldur_backlight_set_blank(want ? 1 : 0);
    }
    if (prev != want) {
        printf("BALDUR GopDisplay: soft_blank -> %u\n", want);
    }
}

extern "C" int baldur_gop_toggle_soft_blank(void)
{
    const int next = baldur_gop_is_soft_blank() ? 0 : 1;
    baldur_gop_set_soft_blank(next);
    return next;
}

extern "C" bool native_legacy_gop_mapping_observed(IOService *display, IOMemoryMap *mapping,
                                                   uint32_t width, uint32_t height)
{
    if (!display || !mapping || !width || !height) {
        return false;
    }
    uint32_t sample = 0;
    PE_parse_boot_argn("baldur-gop-sample", &sample, sizeof(sample));
    __atomic_store_n(&gPixelSampleEnabled, sample == 1, __ATOMIC_RELAXED);
    gBootScanoutBytes = (uint64_t)mapping->getLength();
    __atomic_store_n(&gBootScanoutVa, (uintptr_t)mapping->getVirtualAddress(), __ATOMIC_RELEASE);
    return mapping->getVirtualAddress() != 0 && mapping->getLength() != 0;
}

extern "C" void baldur_gop_blank_now(void)
{
    const uintptr_t va = __atomic_load_n(&gBootScanoutVa, __ATOMIC_ACQUIRE);
    const uint64_t bytes = gBootScanoutBytes;
    if (!va || !bytes || (bytes & 3u) != 0) {
        return;
    }
    volatile uint32_t *pixels = reinterpret_cast<volatile uint32_t *>(va);
    const uint64_t count = bytes / 4u;
    for (uint64_t i = 0; i < count; ++i) {
        pixels[i] = 0xff000000u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" void native_legacy_power_transition(bool on)
{
    static int lastState = -1;
    const int next = on ? 1 : 0;
    if (lastState == next) {
        return;
    }
    lastState = next;
    printf("BALDUR GopDisplay: pm transition -> %s\n", on ? "ON" : "OFF");
    (void)baldur_backlight_power(on);
}

extern "C" void native_legacy_registration_observed(IOService *display)
{
    if (display) {
        printf("BALDUR GopDisplay: registered %s\n", display->getName());
    }
}

extern "C" void native_legacy_swap_stage(unsigned stage)
{
    /* pl52: the display raises stage 1 on the flip and further stages on later
     * paths; recording which ones were reached separates "the swap never got
     * here" from "the swap got here and the scanout did not follow". */
    if (stage < 32 && !(gSwapStagesSeen & (1u << stage))) {
        gSwapStagesSeen |= 1u << stage;
        printf("BALDUR GopDisplay: swap stage %u reached\n", stage);
    }
}

extern "C" void native_legacy_client_enter(task_t task, uint32_t type)
{
    gClientEntries = gClientEntries + 1;
    if (!gClientLogged) {
        gClientLogged = true;
        printf("BALDUR GopDisplay: first user client entry type=%u task=%p\n",
               (unsigned)type, (void *)task);
    }
}

extern "C" void native_legacy_client_observed(IOReturn status, IOUserClient *client)
{
    if (!gClientObservedLogged) {
        gClientObservedLogged = true;
        printf("BALDUR GopDisplay: first user client status=%x client=%p entries=%llu\n",
               (unsigned)status, (void *)client, (unsigned long long)gClientEntries);
    }
}

extern "C" void native_legacy_mode_observed(unsigned which, uint32_t first, uint32_t second,
                                            IOReturn status)
{
    /* The six macOS IOMFB display-client entry points, in the order
     * setDigitalOutMode, setDisplayDevice, setGammaTable, setColorRemapMode,
     * getColorRemapMode, swapSetColorMatrix. A first call that answers
     * kIOReturnUnsupported here is the reason WindowServer never presents. */
    if (which < 7 && !gModeLogged[which]) {
        gModeLogged[which] = true;
        printf("BALDUR GopDisplay: first mode call %u args=%08x/%08x status=%x\n",
               which, (unsigned)first, (unsigned)second, (unsigned)status);
    }
}

extern "C" void native_legacy_pm_observed(unsigned event, IOReturn status, unsigned long ordinal)
{
    (void)event;
    (void)status;
    (void)ordinal;
}

extern "C" void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx,
                                             uint64_t miny, uint64_t maxx, uint64_t maxy)
{
    gFrames = gFrames + 1;
    if (!gFrameLogged) {
        gFrameLogged = true;
        printf("BALDUR GopDisplay: first frame kind=%u count=%llu rect=%llu,%llu-%llu,%llu\n",
               (unsigned)kind, (unsigned long long)count, (unsigned long long)minx,
               (unsigned long long)miny, (unsigned long long)maxx, (unsigned long long)maxy);
    }
}

extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors, const uint64_t *counts, uint64_t other)
{
    (void)colors;
    (void)counts;
    (void)other;
}

extern "C" void native_legacy_swap_validation_observed(bool accepted, unsigned reason,
                                                       const void *request, const void *surface)
{
    /* Reasons: 1 gate off or no request, 2 no single surface, 3 layers/rects/
     * options/dimensions refused, 4 surface format/geometry/backing refused,
     * 5 accepted blank swap, 0 accepted. */
    if (accepted) {
        if (!gAcceptLogged) {
            gAcceptLogged = true;
            OSObject *object = (OSObject *)const_cast<void *>(surface);
            printf("BALDUR GopDisplay: first swap accepted reason=%u request=%p surface=%p "
                   "%llux%llu fmt=%08x planes=%u stride=%llu alloc=%llu\n",
                   reason, request, surface,
                   (unsigned long long)native_legacy_surface_width(object),
                   (unsigned long long)native_legacy_surface_height(object),
                   (unsigned)native_legacy_surface_format(object),
                   (unsigned)native_legacy_surface_planes(object),
                   (unsigned long long)native_legacy_surface_stride(object),
                   (unsigned long long)native_legacy_surface_allocation(object));
        }
    } else if (!gRejectLogged) {
        gRejectLogged = true;
        printf("BALDUR GopDisplay: first swap rejected reason=%u request=%p surface=%p\n",
               reason, request, surface);
    }
}

extern "C" void native_legacy_surface_rejected(uint64_t width, uint64_t height, uint32_t format,
                                               uint32_t planes, uint64_t stride, uint64_t allocation,
                                               uint64_t length)
{
    gRejectedSurfaces = gRejectedSurfaces + 1;
    if (!gSurfaceLogged) {
        gSurfaceLogged = true;
        printf("BALDUR GopDisplay: first surface rejected %llux%llu fmt=%08x planes=%u "
               "stride=%llu alloc=%llu length=%llu\n",
               (unsigned long long)width, (unsigned long long)height, (unsigned)format,
               (unsigned)planes, (unsigned long long)stride,
               (unsigned long long)allocation, (unsigned long long)length);
    }
}

/* The scanout copy writes the same framebuffer the DPU reads, and the copy takes about 10 ms
 * at 3200x2000 - most of a 60 Hz frame. Starting it at an arbitrary point means the panel
 * fetches a surface that is part written, which is what the occasional flat-green tile in the
 * corner of the lock screen is: the composer's pixels never reached that region.
 *
 * Hardware direct scanout would remove the copy entirely, but on this board it is gated behind
 * native_ufs_dpu_state bit 31, and the driver that sets that bit (ShengUfs) refuses to start at
 * all when the Sheng-only SMMU boot arguments are present. Measured: sheng-dpu or
 * sheng-dpu-scanout makes NativeUfs::start() return false, which takes the root volume with it
 * and kills the kernel before the console exists. So the copy has to be scheduled instead.
 *
 * caihong's padLatch() solves the same problem the same way and is the reference here: read the
 * two INTF frame counters, and only commit when they have moved since the previous look. An
 * unchanged counter means the display is still fetching the frame that is already up, and a
 * changed one means a frame boundary has just gone by.
 *
 * Registers are read only. The MDP window is the same one startDirect() maps, but this does not
 * depend on startDirect() succeeding: it takes its own mapping so the wait still works while
 * direct scanout is unavailable. Offsets are relative to 0xae01000, i.e. caihong's (measured
 * from 0xae00000) minus 0x1000; the CTL flush word agrees at 0x15018 == 0x16018 - 0x1000. */
namespace {
constexpr uint64_t kScanoutCtlBase = 0x0ae01000ull;
constexpr uint32_t kScanoutCtlBytes = 0x8f000u;
/* INTF frame counters, one per DSI link. caihong reads these at 0x360ac / 0x370ac. */
constexpr uint32_t kIntfFrameCounter[2] = {0x350acu, 0x360acu};
/* CTL flush/status word. Bits 0..1 assert while a flush is pending. */
constexpr uint32_t kCtlFlushStatus = 0x15018u;

/* One frame of polling. A wait longer than this cannot help a copy that takes 10 ms anyway. */
constexpr unsigned kScanoutWaitPolls = 64;
constexpr unsigned kScanoutWaitPollUs = 250;

/* If the counters do not move for this many swaps in a row the display is not the one this
 * driver thinks it is (a different INTF layout, or scanning left off), and waiting 16 ms every
 * swap would halve the frame rate for nothing. Give up on the wait and copy straight through,
 * which is exactly the behaviour before this change. */
constexpr unsigned kScanoutGiveUpAfter = 8;

volatile uint32_t *gScanoutCtl;
uint32_t gScanoutCounter[2];
bool gScanoutCounterValid;
bool gScanoutMapTried;
bool gScanoutDisabled;
unsigned gScanoutMisses;

volatile uint32_t *scanoutCtl(void)
{
    if (gScanoutMapTried) return gScanoutCtl;
    gScanoutMapTried = true;
    IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
        kScanoutCtlBase, kScanoutCtlBytes, kIODirectionIn);
    if (!desc) return nullptr;
    IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
    desc->release();
    if (!map) return nullptr;
    /* Deliberately leaked for the life of the kernel: the window is small, the display keeps it
     * for as long as it scans, and there is no unambiguous place to tear it down from. */
    gScanoutCtl = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    return gScanoutCtl;
}

uint32_t scanoutWord(volatile uint32_t *base, uint32_t offset)
{
    return base[offset / 4u];
}
} // namespace

extern "C" bool native_legacy_prepare_scanout(void)
{
    static int scanoutWait = -1;
    if (scanoutWait < 0) {
        int v = 0;
        (void)PE_parse_boot_argn("baldur-gop-scanout-wait", &v, sizeof(v));
        scanoutWait = (v != 0) ? 1 : 0;
    }
    if (!scanoutWait || gScanoutDisabled) return true;
    volatile uint32_t *ctl = scanoutCtl();
    if (!ctl) return true;   /* no window: keep the previous behaviour rather than fail a swap */

    /* Wait for the frame boundary that follows a look at both counters, so the copy starts as
     * soon as the display has moved on instead of anywhere inside the frame it is scanning. */
    for (unsigned poll = 0; poll < kScanoutWaitPolls; ++poll) {
        const uint32_t left = scanoutWord(ctl, kIntfFrameCounter[0]);
        const uint32_t right = scanoutWord(ctl, kIntfFrameCounter[1]);
        if (gScanoutCounterValid &&
            (left != gScanoutCounter[0] || right != gScanoutCounter[1]) &&
            !(scanoutWord(ctl, kCtlFlushStatus) & 0x3u)) {
            gScanoutCounter[0] = left;
            gScanoutCounter[1] = right;
            gScanoutMisses = 0;
            return true;
        }
        if (!gScanoutCounterValid) {
            gScanoutCounter[0] = left;
            gScanoutCounter[1] = right;
            gScanoutCounterValid = true;
        }
        IODelay(kScanoutWaitPollUs);
    }
    /* The counters did not move. Take the frame anyway: a dropped swap shows up as a stutter,
     * while refusing here would stop the compositor entirely. If that keeps happening the wait
     * is not describing this display, so stop paying for it. */
    gScanoutCounter[0] = scanoutWord(ctl, kIntfFrameCounter[0]);
    gScanoutCounter[1] = scanoutWord(ctl, kIntfFrameCounter[1]);
    if (++gScanoutMisses >= kScanoutGiveUpAfter) gScanoutDisabled = true;
    return true;
}

extern "C" void native_legacy_transfer_observed(IOReturn status, const void *request, uint64_t bytes)
{
    if (status == kIOReturnSuccess) {
        gTransfers = gTransfers + 1;
        if (!gTransferOkLogged) {
            gTransferOkLogged = true;
            printf("BALDUR GopDisplay: first transfer ok bytes=%llu request=%p transfers=%llu\n",
                   (unsigned long long)bytes, request, (unsigned long long)gTransfers);
        }
    } else if (!gTransferFailLogged) {
        gTransferFailLogged = true;
        printf("BALDUR GopDisplay: first transfer failed status=%x request=%p\n",
               (unsigned)status, request);
    }
}

volatile uint64_t gCopyCount;
volatile uint64_t gCopyTicksLast;
volatile uint64_t gCopyTicksMax;
volatile uint64_t gCopyTicksSum;
volatile uint64_t gCopyBytesLast;

extern "C" void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes)
{
    gCopyCount = gCopyCount + 1;
    gCopyTicksLast = ticks;
    gCopyTicksSum = gCopyTicksSum + ticks;
    gCopyBytesLast = bytes;
    if (ticks > gCopyTicksMax) {
        gCopyTicksMax = ticks;
    }
}

extern "C" uint64_t native_legacy_gop_sample_begin(uint32_t *before, unsigned capacity,
    const void *source, uint64_t sourceBytes, uint64_t sourceStride,
    const volatile void *scanout, uint64_t scanoutBytes, uint64_t scanoutStride,
    uint32_t width, uint32_t height)
{
    if (!__atomic_load_n(&gPixelSampleEnabled, __ATOMIC_RELAXED)) return 0;
    const uint64_t frame = __atomic_add_fetch(&gPixelSampleFrame, 1, __ATOMIC_RELAXED);
    if (frame > 4 && frame % 16) return 0;
    if (!before || capacity < kPixelSampleCount || ((uintptr_t(scanout) | scanoutStride) & 3) != 0 ||
        !pixelSampleLayout(source, sourceBytes, sourceStride, width, height) ||
        !pixelSampleLayout(scanout, scanoutBytes, scanoutStride, width, height)) return 0;

    const auto *sourceBytesAt = static_cast<const uint8_t *>(source);
    for (unsigned region = 0; region < kPixelSampleRegionCount; ++region) {
        for (unsigned point = 0; point < kPixelSamplesPerRegion; ++point) {
            uint64_t x, y;
            pixelSamplePoint(region, point, width, height, x, y);
            memcpy(&before[region * kPixelSamplesPerRegion + point],
                   sourceBytesAt + y * sourceStride + x * sizeof(uint32_t), sizeof(uint32_t));
        }
    }
    return frame;
}

// Called after the scanout store barrier, before the swap retires and while both maps are live.
extern "C" void native_legacy_gop_sample_end(uint64_t frame, uint64_t timeUs, const uint32_t *before,
    const void *source, uint64_t sourceStride, uint64_t sourceOffset, uint32_t format,
    const volatile void *scanout, uint64_t scanoutStride, uint32_t width, uint32_t height)
{
    const auto *sourceBytesAt = static_cast<const uint8_t *>(source);
    const auto *scanoutBytesAt = static_cast<const volatile uint8_t *>(scanout);
    PixelSampleResult result = {frame, timeUs, sourceStride, sourceOffset, scanoutStride, format, width, height, {}};
    bool sourceChanged = false, scanoutMismatch = false;
    for (unsigned region = 0; region < kPixelSampleRegionCount; ++region) {
        auto &counts = result.counts[region];
        for (unsigned point = 0; point < kPixelSamplesPerRegion; ++point) {
            uint64_t x, y;
            pixelSamplePoint(region, point, width, height, x, y);
            const uint32_t first = before[region * kPixelSamplesPerRegion + point];
            uint32_t after;
            const uint64_t column = x * sizeof(uint32_t);
            memcpy(&after, sourceBytesAt + y * sourceStride + column, sizeof(after));
            const auto *target = reinterpret_cast<const volatile uint32_t *>(scanoutBytesAt + y * scanoutStride + column);
            const uint32_t scanned = *target;
            counts.sourceBlack += pixelSampleBlack(first);
            counts.scanoutBlack += pixelSampleBlack(scanned);
            counts.sourceGreen += pixelSampleGreen(first);
            counts.scanoutGreen += pixelSampleGreen(scanned);
            counts.sourceChanged += first != after;
            counts.scanoutMismatch += first == after && first != scanned;
        }
        sourceChanged |= counts.sourceChanged != 0;
        scanoutMismatch |= counts.scanoutMismatch != 0;
    }
    if (!lockPixelSampleResult()) return;
    gPixelSampleResult = result;
    ++gPixelSampleReports;
    gPixelSampleChangedFrames += sourceChanged;
    gPixelSampleMismatchFrames += scanoutMismatch;
    unlockPixelSampleResult();
}

extern "C" bool native_legacy_gop_frame_begin(const void *source, uint64_t sourceBytes, uint64_t sourceStride,
    const volatile void *scanout, uint64_t scanoutBytes, uint64_t scanoutStride, uint32_t width, uint32_t height)
{
    if (__atomic_load_n(&gFrameState, __ATOMIC_RELAXED) != kFrameArmed ||
        ((uintptr_t(scanout) | scanoutStride) & 3) != 0 ||
        !pixelSampleLayout(source, sourceBytes, sourceStride, width, height) ||
        !pixelSampleLayout(scanout, scanoutBytes, scanoutStride, width, height)) return false;

    uint32_t expected = kFrameArmed;
    if (!__atomic_compare_exchange_n(&gFrameState, &expected, kFrameCapturing, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return false;
    const auto *bytes = static_cast<const uint8_t *>(source);
    frameThumbnail(gFrameCapture->source, width, height, sourceStride, [bytes](uint64_t offset) {
        uint32_t pixel;
        memcpy(&pixel, bytes + offset, sizeof(pixel));
        return pixel;
    });
    return true;
}

// The CPU copy's error path leaves the explicit request armed for a later swap.
extern "C" void native_legacy_gop_frame_abort(void)
{
    __atomic_store_n(&gFrameState, kFrameArmed, __ATOMIC_RELEASE);
}

// Called after the scanout store barrier with the same validated mapping and geometry.
extern "C" void native_legacy_gop_frame_end(uint64_t timeUs, uint32_t format,
    const volatile void *scanout, uint64_t scanoutStride, uint32_t width, uint32_t height)
{
    const auto *bytes = static_cast<const volatile uint8_t *>(scanout);
    frameThumbnail(gFrameCapture->scanout, width, height, scanoutStride, [bytes](uint64_t offset) {
        return *reinterpret_cast<const volatile uint32_t *>(bytes + offset);
    });
    gFrameCapture->timeUs = timeUs;
    gFrameCapture->format = format;
    gFrameCapture->width = width;
    gFrameCapture->height = height;
    __atomic_store_n(&gFrameState, kFrameReady, __ATOMIC_RELEASE);
}

extern "C" void baldur_gop_frame_command(const char *arg, void (*emit)(const char *, size_t))
{
    if (!emit) return;
    if (!arg) arg = "";
    const bool arm = strcmp(arg, "arm") == 0;
    const bool status = *arg == '\0' || strcmp(arg, "status") == 0;
    uint32_t id = 0, row = 0;
    bool scanout = false;
    if (!arm && !status && !frameReadArgs(arg, id, scanout, row)) {
        frameCommandError(emit, "syntax");
        return;
    }
    const bool enabled = frameCaptureRequested();
    if (!enabled && !arm && !status) {
        frameCommandError(emit, "disabled");
        return;
    }
    // Capture writes without this lock. The display publishes immutable buffers
    // only when it sets Ready, and only the command path can rearm Ready.
    if (__atomic_exchange_n(&gFrameCommandLock, 1, __ATOMIC_ACQUIRE)) {
        frameCommandError(emit, "busy");
        return;
    }
    uint32_t state = __atomic_load_n(&gFrameState, __ATOMIC_ACQUIRE);
    char line[4 * kFrameWidth + 80];
    int bytes = 0;
    if (arm || status) {
        if (arm && enabled && (state == kFrameIdle || state == kFrameReady)) {
            if (!gFrameCapture) gFrameCapture = static_cast<FrameCapture *>(IOMallocZeroData(sizeof(FrameCapture)));
            if (!gFrameCapture) {
                __atomic_store_n(&gFrameCommandLock, 0, __ATOMIC_RELEASE);
                frameCommandError(emit, "no-memory");
                return;
            }
            if (++gFrameCapture->id == 0) ++gFrameCapture->id;
            state = kFrameArmed;
            __atomic_store_n(&gFrameState, state, __ATOMIC_RELEASE);
        }
        const char *name = !enabled ? "disabled" : state == kFrameIdle ? "idle" :
                           state == kFrameArmed ? "armed" : state == kFrameCapturing ? "capturing" : "ready";
        id = enabled && gFrameCapture ? gFrameCapture->id : 0;
        if (state == kFrameReady && enabled) {
            bytes = snprintf(line, sizeof(line), "BALDUR FRAME status state=%s id=%u w=%u h=%u "
                             "us=%llu format=%08x source_w=%u source_h=%u\n", name, id, kFrameWidth, kFrameHeight,
                             (unsigned long long)gFrameCapture->timeUs, gFrameCapture->format,
                             gFrameCapture->width, gFrameCapture->height);
        } else {
            bytes = snprintf(line, sizeof(line), "BALDUR FRAME status state=%s id=%u w=%u h=%u\n",
                             name, id, kFrameWidth, kFrameHeight);
        }
    } else if (state != kFrameReady || id != gFrameCapture->id) {
        __atomic_store_n(&gFrameCommandLock, 0, __ATOMIC_RELEASE);
        frameCommandError(emit, state != kFrameReady ? "not-ready" : "wrong-id");
        return;
    } else {
        bytes = snprintf(line, sizeof(line), "BALDUR FRAME row id=%u side=%s y=%u data=", id, scanout ? "dst" : "src", row);
        if (bytes > 0 && size_t(bytes) + kFrameWidth * 4 < sizeof(line)) {
            const auto &pixels = scanout ? gFrameCapture->scanout[row] : gFrameCapture->source[row];
            constexpr char hex[] = "0123456789abcdef";
            for (const uint16_t pixel : pixels) {
                line[bytes++] = hex[(pixel >> 12) & 15];
                line[bytes++] = hex[(pixel >> 8) & 15];
                line[bytes++] = hex[(pixel >> 4) & 15];
                line[bytes++] = hex[pixel & 15];
            }
            line[bytes++] = '\n';
        } else {
            bytes = 0;
        }
    }
    __atomic_store_n(&gFrameCommandLock, 0, __ATOMIC_RELEASE);
    if (bytes > 0 && size_t(bytes) < sizeof(line)) emit(line, size_t(bytes));
}

extern "C" void native_legacy_retirement_observed(IOService *display)
{
    gRetirements = gRetirements + 1;
    if (!gRetireLogged) {
        gRetireLogged = true;
        printf("BALDUR GopDisplay: first retirement display=%p retires=%llu\n",
               (void *)display, (unsigned long long)gRetirements);
    }
}

extern "C" void baldur_gop_display_report(void)
{
    /* pl52: the CDC "disp" verb. Everything the pl51 log could not show: how many
     * clients arrived, how many frames reached the scanout, and - the decisive
     * one - where each submitted swap stopped inside the lifecycle below. */
    printf("BALDUR GopDisplay: disp clients=%llu frames=%llu transfers=%llu retire=%llu "
           "vsync_send=%llu vsync_deliv=%llu rejected=%llu hotplug=%llu swapinfo=%llu/%llu "
           "guards=%llu\n",
           (unsigned long long)gClientEntries, (unsigned long long)gFrames,
           (unsigned long long)gTransfers, (unsigned long long)gRetirements,
           (unsigned long long)gVsyncSends, (unsigned long long)gVsyncDelivered,
           (unsigned long long)gRejectedSurfaces, (unsigned long long)gHotplugSends,
           (unsigned long long)gSwapInfoSends, (unsigned long long)gSwapInfoDelivered,
           (unsigned long long)gGuardHits);
    printf("BALDUR GopDisplay: swap validated=%u kicks=%u inflight=%u notready=%u nohead=%u "
           "latchbusy=%u fence=%u copy=%u blank=%u flips=%u latches=%u retires=%u slow=%u "
           "maxus=%u totalus=%u depth=%u\n",
           native_legacy_swapstat[0], native_legacy_swapstat[1], native_legacy_swapstat[2],
           native_legacy_swapstat[3], native_legacy_swapstat[4], native_legacy_swapstat[5],
           native_legacy_swapstat[6], native_legacy_swapstat[7], native_legacy_swapstat[8],
           native_legacy_swapstat[9], native_legacy_swapstat[10], native_legacy_swapstat[11],
           native_legacy_swapstat[12], native_legacy_swapstat[13], native_legacy_swapstat[14],
           native_legacy_swapstat[15]);
    printf("BALDUR GopDisplay: formats bgra=%u abgr=%u half=%u refused=%u lastfmt=%08x "
           "direct=%u gpu8=%u gpu16=%u cpu8=%u cpu16=%u\n",
           native_legacy_formats[0], native_legacy_formats[1], native_legacy_formats[2],
           native_legacy_formats[3], native_legacy_formats[4], native_legacy_formats[5],
           native_legacy_formats[6], native_legacy_formats[7], native_legacy_formats[8],
           native_legacy_formats[9]);
    printf("BALDUR GopDisplay: scanout flips=%u mapped=%u mapfail=%u released=%u copies=%u "
           "bootflips=%u gpuwait=%u waitus=%u maxwait=%u long250=%u miss8=%u "
           "surfaces=%u checked=%u\n",
           native_legacy_direct[0], native_legacy_direct[1], native_legacy_direct[2],
           native_legacy_direct[6], native_legacy_direct[7], native_legacy_direct[8],
           native_legacy_direct[9], native_legacy_direct[10], native_legacy_direct[11],
           native_legacy_direct[12], native_legacy_direct[13],
           native_legacy_surfaces[0], native_legacy_surfaces[1]);
    /* Whether prepare_scanout() is actually pacing the copy. counters holds the two INTF frame
     * values it last saw: if they never differ, the window it reads is not the one this display
     * advances, and the wait has switched itself off (disabled=1). */
    printf("BALDUR GopDisplay: scanoutwait counters=%u/%u valid=%u disabled=%u misses=%u\n",
           (unsigned)gScanoutCounter[0], (unsigned)gScanoutCounter[1],
           (unsigned)gScanoutCounterValid, (unsigned)gScanoutDisabled,
           (unsigned)gScanoutMisses);
    {
        uint64_t lastNs = 0, maxNs = 0, sumNs = 0;
        const uint64_t cnt = gCopyCount;
        absolutetime_to_nanoseconds(gCopyTicksLast, &lastNs);
        absolutetime_to_nanoseconds(gCopyTicksMax, &maxNs);
        absolutetime_to_nanoseconds(gCopyTicksSum, &sumNs);
        printf("BALDUR GopDisplay: copy n=%llu bytes=%llu last_us=%llu avg_us=%llu max_us=%llu\n",
               (unsigned long long)cnt, (unsigned long long)gCopyBytesLast,
               (unsigned long long)(lastNs / 1000ull),
               (unsigned long long)(cnt ? (sumNs / 1000ull) / cnt : 0ull),
               (unsigned long long)(maxNs / 1000ull));
    }

    if (!__atomic_load_n(&gPixelSampleEnabled, __ATOMIC_RELAXED) || !lockPixelSampleResult()) return;
    const auto sample = gPixelSampleResult;
    const uint64_t reports = gPixelSampleReports;
    const uint64_t sourceChanged = gPixelSampleChangedFrames;
    const uint64_t scanoutMismatch = gPixelSampleMismatchFrames;
    unlockPixelSampleResult();
    printf("BALDUR GopDisplay: sample reports=%llu changed_frames=%llu mismatch_frames=%llu "
           "cpu_frame=%llu us=%llu %ux%u format=%08x source_stride=%llu source_offset=%llu scanout_stride=%llu\n",
           (unsigned long long)reports, (unsigned long long)sourceChanged, (unsigned long long)scanoutMismatch,
           (unsigned long long)sample.frame, (unsigned long long)sample.timeUs, sample.width, sample.height, sample.format,
           (unsigned long long)sample.sourceStride, (unsigned long long)sample.sourceOffset, (unsigned long long)sample.scanoutStride);
    if (!reports) return;
    for (unsigned region = 0; region < kPixelSampleRegionCount; ++region) {
        const auto &counts = sample.counts[region];
        printf("BALDUR GopDisplay: sample %s points=%u black_src/dst=%u/%u green_src/dst=%u/%u changed=%u mismatch=%u\n",
               kPixelSampleRegions[region].name, kPixelSamplesPerRegion, counts.sourceBlack, counts.scanoutBlack,
               counts.sourceGreen, counts.scanoutGreen, counts.sourceChanged, counts.scanoutMismatch);
    }
}

extern "C" bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride,
                                        uint32_t width, uint32_t height, uint32_t format)
{
    // The Adreno presenter (NativeGOPPresenter) is not part of this archive: the
    // backend keeps the CPU copy path and never claims a GPU fence.
    (void)display;
    (void)memory;
    (void)stride;
    (void)width;
    (void)height;
    (void)format;
    return false;
}

extern "C" void native_legacy_gpu_fallback_observed(int status)
{
    (void)status;
}

extern "C" void native_legacy_vsync_notify(void *display, uint64_t timestamp, uint64_t continuousTime,
                                           uint64_t interval)
{
    /* The family's own display-refresh sender. The render server paces its
     * display timer by these messages; pl46's no-op left it without a vblank. */
    gVsyncSends = gVsyncSends + 1;
    typedef void (*Fn)(void *, uint64_t, uint64_t, uint64_t);
    Fn send = legacyFamilyFunction<Fn>(kLegacySwapNotifyDispatchFixture);
    if (!display || !send) {
        if (!gVsyncLogged) {
            gVsyncLogged = true;
            printf("BALDUR GopDisplay: vsync sender unavailable (display=%p slide=%llx), clients get no vblank\n",
                   (void *)display, (unsigned long long)gIoavSlide);
        }
        return;
    }
    if (!gVsyncLogged) {
        gVsyncLogged = true;
        printf("BALDUR GopDisplay: vsync sender live (fixture %llx + slide %llx)\n",
               (unsigned long long)kLegacySwapNotifyDispatchFixture, (unsigned long long)gIoavSlide);
    }
    send(display, timestamp, continuousTime, interval);
    gVsyncDelivered = gVsyncDelivered + 1;
}

extern "C" bool native_legacy_set_refresh_properties(void *display)
{
    /* Publishes IOMFBDisplayRefresh through slot-301 refresh words. Nothing in
     * the family calls it; without it the render server keeps its own 1/60 s
     * heartbeat, so this is pacing fidelity rather than a hard blocker. */
    typedef bool (*Fn)(void *);
    Fn publish = legacyFamilyFunction<Fn>(kLegacyRefreshPropertiesFixture);
    if (!display || !publish) {
        if (!gRefreshLogged) {
            gRefreshLogged = true;
            printf("BALDUR GopDisplay: refresh publisher unavailable (display=%p), render server keeps 1/60 s\n",
                   (void *)display);
        }
        return false;
    }
    bool ok = publish(display);
    if (!gRefreshLogged) {
        gRefreshLogged = true;
        printf("BALDUR GopDisplay: IOMFBDisplayRefresh published=%d\n", ok ? 1 : 0);
    }
    return ok;
}

extern "C" void native_legacy_vsync_observed(unsigned event, unsigned hz)
{
    static uint32_t seenMask = 0u;
    if (event < 16u && !(seenMask & (1u << event))) {
        seenMask |= (1u << event);
        printf("BALDUR GopDisplay: vsync event=%u hz=%u\n", event, hz);
    }
}

namespace {
volatile uint32_t gDynamicRotate = 0xffffffffu;
}

extern "C" unsigned baldur_gop_get_rotate(void)
{
    uint32_t r = __atomic_load_n(&gDynamicRotate, __ATOMIC_ACQUIRE);
    if (r == 0xffffffffu) {
        unsigned v = 0u;
        PE_parse_boot_argn("baldur-rotate", &v, sizeof(v));
        r = (v == 90u || v == 180u || v == 270u) ? v : 0u;
        __atomic_store_n(&gDynamicRotate, r, __ATOMIC_RELEASE);
    }
    return r;
}

extern "C" void baldur_gop_set_rotate(unsigned rot)
{
    if (rot != 0u && rot != 90u && rot != 180u && rot != 270u) {
        return;
    }
    __atomic_store_n(&gDynamicRotate, rot, __ATOMIC_RELEASE);
    printf("BALDUR GopDisplay: dynamic rotate -> %u\n", rot);
}

/* Pure read-only MDSS DPU 13.0 + apps-smmu probe (SM8850P / TB323FU).
 * Uses exact DPU 13.0 block offsets (verified against SM8845P/SM8850P live DTS):
 *   - MDSS @ 0x09800000 (size 0x1c9000): CTL0 +0x20000, VIG0/1 REC0 +0x2d000/+0x36000,
 *     INTF0/1/2 +0x18e000/+0x18f000/+0x190000 (FRAME_COUNT at +0xac, LINE_COUNT at +0xb0)
 *   - apps-smmu @ 0x15000000 (size 0x0d0000): display SID 0x800 SMR/S2CR/CB inspection */
extern "C" void baldur_dpu_probe_readonly(void)
{
    uint32_t probe = 1u;
    (void)PE_parse_boot_argn("baldur-dpu-probe", &probe, sizeof(probe));
    if (!probe) {
        return;
    }
    constexpr uint64_t kMdssPa = 0x09800000ull;
    constexpr uint32_t kMdssLen = 0x1c9000u;
    IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
        kMdssPa, kMdssLen, kIODirectionIn);
    if (!desc) {
        printf("BALDUR DPU-Probe: IOMemoryDescriptor failed\n");
        return;
    }
    IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
    desc->release();
    if (!map || !map->getVirtualAddress()) {
        OSSafeReleaseNULL(map);
        printf("BALDUR DPU-Probe: map failed\n");
        return;
    }
    volatile const uint8_t *mdss = reinterpret_cast<volatile const uint8_t *>(map->getVirtualAddress());
    auto rd = [mdss](uint32_t off) -> uint32_t {
        uint32_t v = 0;
        volatile const uint8_t *addr = mdss + off;
        __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(addr) : "memory");
        return v;
    };

    const uint32_t mdssVer = rd(0x0000u);
    const uint32_t mdpVer  = rd(0x1000u);
    printf("BALDUR DPU13-Probe: MDSS_VER=%08x MDP_VER=%08x\n", mdssVer, mdpVer);

    /* DPU 13.0 SSPP REC0 offsets (addr +0x4c, stride +0x5c, src_size +0x14, src_xy +0x18). */
    struct Sspp13 { uint32_t rec0; const char *name; };
    static constexpr Sspp13 kSspps[] = {
        {0x02d000u, "VIG0"}, {0x036000u, "VIG1"}, {0x03f000u, "VIG2"}, {0x048000u, "VIG3"},
        {0x099000u, "DMA0"}, {0x0a2000u, "DMA1"}, {0x0ab000u, "DMA2"}, {0x0b4000u, "DMA3"},
    };
    for (const auto &s : kSspps) {
        const uint32_t a0 = rd(s.rec0 + 0x4cu);
        const uint32_t st = rd(s.rec0 + 0x5cu) & 0xffffu;
        const uint32_t sz = rd(s.rec0 + 0x14u);
        const uint32_t xy = rd(s.rec0 + 0x18u);
        if (a0 >= 0x80000000u && a0 < 0xfff00000u) {
            printf("BALDUR DPU13-Probe: %s rec0=%#x addr=%08x stride=%u sz=%ux%u xy=%ux%u\n",
                   s.name, s.rec0, a0, st, sz & 0xffffu, sz >> 16, xy & 0xffffu, xy >> 16);
        }
    }
    for (unsigned c = 0; c < 4u; ++c) {
        const uint32_t base = 0x20000u + c * 0x1000u;
        const uint32_t intf = rd(base + 0xf4u);
        const uint32_t flsh = rd(base + 0x18u);
        if (intf || flsh) {
            printf("BALDUR DPU13-Probe: CTL%u intf_active=%08x flush=%08x\n", c, intf, flsh);
        }
    }
    /* Sample DPU 13.0 INTF0/1/2 frame & line counters over 100 ms. */
    const uint32_t f0a = rd(0x18e0acu), f1a = rd(0x18f0acu), f2a = rd(0x1900acu);
    const uint32_t l1a = rd(0x18f0b0u), l2a = rd(0x1900b0u);
    IOSleep(100);
    const uint32_t f0b = rd(0x18e0acu), f1b = rd(0x18f0acu), f2b = rd(0x1900acu);
    const uint32_t l1b = rd(0x18f0b0u), l2b = rd(0x1900b0u);
    printf("BALDUR DPU13-Probe: INTF 100ms dF=%u/%u/%u (est Hz=%u/%u/%u) lines1=%u->%u lines2=%u->%u\n",
           f0b - f0a, f1b - f1a, f2b - f2a,
           (f0b - f0a) * 10u, (f1b - f1a) * 10u, (f2b - f2a) * 10u,
           l1a, l1b, l2a, l2b);
    map->release();

    /* Read-only apps-smmu SID 0x800 (display) survey for future DPU zero-copy scanout. */
    IOMemoryDescriptor *sdesc = IOMemoryDescriptor::withPhysicalAddress(
        0x15000000ull, 0x0d0000u, kIODirectionIn);
    if (sdesc) {
        IOMemoryMap *smap = sdesc->map(kIOMapAnywhere | kIOMapInhibitCache);
        sdesc->release();
        if (smap && smap->getVirtualAddress()) {
            volatile const uint8_t *smmu = reinterpret_cast<volatile const uint8_t *>(smap->getVirtualAddress());
            auto srd = [smmu](uint32_t off) -> uint32_t {
                uint32_t v = 0;
                volatile const uint8_t *addr = smmu + off;
                __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(addr) : "memory");
                return v;
            };
            const uint32_t id0 = srd(0x20u);
            const uint32_t id1 = srd(0x24u);
            const uint32_t numSmr = id0 & 0xffu;
            const uint32_t shift = (id1 & 0x80000000u) ? 16u : 12u;
            const uint32_t pages = 2u << ((id1 >> 28) & 7u);
            const uint32_t gr1 = 1u << shift;
            for (uint32_t i = 0; i < numSmr && i < 128u; ++i) {
                const uint32_t smr = srd(0x800u + 4u * i);
                if ((smr & 0x80000000u) == 0u) continue;
                const uint32_t sid = smr & 0x7fffu;
                const uint32_t mask = (smr >> 16) & 0x7fffu;
                if ((0x800u & ~mask) == (sid & ~mask)) {
                    const uint32_t s2cr = srd(0xc00u + 4u * i);
                    const uint32_t bank = s2cr & 0xffu;
                    const uint32_t cbar = srd(gr1 + 4u * bank);
                    const uint32_t cbOff = (pages + bank) << shift;
                    const uint32_t sctlr = (cbOff + 0x60u <= 0x0d0000u) ? srd(cbOff + 0x00u) : 0u;
                    const uint32_t fsr = (cbOff + 0x60u <= 0x0d0000u) ? srd(cbOff + 0x58u) : 0u;
                    printf("BALDUR DPU13-Probe: SMMU SID0x800 SMR[%u]=%08x S2CR=%08x CB%u CBAR=%08x SCTLR=%08x FSR=%08x\n",
                           i, smr, s2cr, bank, cbar, sctlr, fsr);
                }
            }
            smap->release();
        } else {
            OSSafeReleaseNULL(smap);
        }
    }
}

extern "C" void native_legacy_swap_info_dispatch(void *display, void *blob)
{
    /* The family's swap-statistics sender. It dereferences the notification
     * object at instance +0x2108 without a null check, so that pointer is tested
     * here first; a display that never started leaves it null and is skipped. */
    gSwapInfoSends = gSwapInfoSends + 1;
    typedef void (*Fn)(void *, void *);
    Fn dispatch = legacyFamilyFunction<Fn>(kLegacySwapInfoDispatchFixture);
    if (!display || !blob || !dispatch) {
        if (!gSwapInfoLogged) {
            gSwapInfoLogged = true;
            printf("BALDUR GopDisplay: swap-info sender unavailable (display=%p blob=%p)\n",
                   (void *)display, blob);
        }
        return;
    }
    uintptr_t notification = 0;
    memcpy(&notification, (const unsigned char *)display + kLegacyNotifyObjectOffset, sizeof(notification));
    if (!notification) {
        if (!gSwapInfoLogged) {
            gSwapInfoLogged = true;
            printf("BALDUR GopDisplay: swap-info sender has no notification object at +%x, skipped\n",
                   kLegacyNotifyObjectOffset);
        }
        return;
    }
    if (!gSwapInfoLogged) {
        gSwapInfoLogged = true;
        printf("BALDUR GopDisplay: swap-info sender live (fixture %llx + slide %llx)\n",
               (unsigned long long)kLegacySwapInfoDispatchFixture, (unsigned long long)gIoavSlide);
    }
    dispatch(display, blob);
    gSwapInfoDelivered = gSwapInfoDelivered + 1;
}

extern "C" void native_legacy_hotplug_notify(void *display, uint64_t state)
{
    /* The family's hotPlug_notify is non-virtual and has no adopted vtable slot;
     * this backend publishes the state directly instead. What the panel
     * connection carries is one word - the gated setter
     * (__ZN25IOMobileFramebufferLegacy23set_hotPlug_state_gatedEj, 26C5035r)
     * stores state at instance +0x2380 and get_digital_out_state_gated() reads
     * it back for the user client - so writing it here keeps the connected
     * answer WindowServer reads at boot. Only the workloop notification push
     * that hotPlug_notify's runAction performs is still missing. */
    gHotplugSends = gHotplugSends + 1;
    if (display) {
        uint32_t value = (uint32_t)state;
        memcpy((unsigned char *)display + kLegacyHotPlugState, &value, sizeof(value));
    }
    printf("BALDUR GopDisplay: hotplug state %llu published to the family\n",
           (unsigned long long)state);
}

extern "C" OSObject *native_legacy_ioav_timing(const void *data, uint32_t standardType, uint32_t timingStandard)
{
    gIoavRequests = gIoavRequests + 1;
    if (!data) {
        printf("BALDUR GopDisplay: IOAV timing called without data\n");
        return nullptr;
    }
    if (!ioavPrepare()) {
        return nullptr;
    }
    /* withData's own sequence: allocate through the class, then initWithData
     * through the object's live vtable (slot 0x170, diversity 0xf722). */
    OSObject *timing = OSMetaClass::allocClassWithName("IOAVVideoTimingElement");
    if (!timing) {
        printf("BALDUR GopDisplay: IOAV timing allocation failed\n");
        return nullptr;
    }
    uintptr_t vtable = ioavObjectVtable(timing);
    uintptr_t expected = kIoavTimingVtableFixture + 16 + gIoavSlide;
    if (vtable != expected) {
        printf("BALDUR GopDisplay: IOAV timing vtable %p != %p, element rejected\n",
               (void *)vtable, (void *)expected);
        timing->release();
        return nullptr;
    }
    typedef bool (*Fn)(void *, const void *, uint32_t, uint32_t);
    Fn initWithData = ioavEntry<Fn>(vtable, kIoavTimingInitWithDataSlot,
                                    kIoavTimingInitWithDataDiversity);
    bool built = initWithData ? initWithData(timing, data, standardType, timingStandard) : false;
    printf("BALDUR GopDisplay: IOAV timing=%p vtable=%p initWithData=%d%s\n",
           (void *)timing, (void *)vtable, built ? 1 : 0,
           initWithData ? "" : " (slot rejected)");
    if (!built) {
        timing->release();
        return nullptr;
    }
    gIoavTimings = gIoavTimings + 1;
    return timing;
}

extern "C" void native_legacy_ioav_timing_colors(OSObject *timing, OSArray *colors)
{
    if (!timing || !colors) {
        printf("BALDUR GopDisplay: IOAV setColorElements skipped (timing=%p colors=%p)\n",
               (void *)timing, (void *)colors);
        return;
    }
    uintptr_t vtable = ioavObjectVtable(timing);
    typedef void (*Fn)(void *, OSArray *);
    Fn setColorElements = vtable ? ioavEntry<Fn>(vtable, kIoavTimingSetColorElementsSlot,
                                                 kIoavTimingSetColorElementsDiversity) : nullptr;
    if (!setColorElements) {
        printf("BALDUR GopDisplay: IOAV setColorElements unavailable (vtable=%p)\n", (void *)vtable);
        return;
    }
    setColorElements(timing, colors);
    printf("BALDUR GopDisplay: IOAV setColorElements done\n");
}

extern "C" OSObject *native_legacy_ioav_color(uint32_t standardType, uint32_t depth, uint32_t encoding,
                                              uint32_t range, uint32_t eotf, uint32_t colorimetry, bool wide,
                                              const OSDictionary *primaries, const OSDictionary *gamma,
                                              const OSDictionary *matrix, const OSSet *capabilities)
{
    gIoavRequests = gIoavRequests + 1;
    if (!ioavPrepare()) {
        return nullptr;
    }
    if (!gIoavSlideValid) {
        printf("BALDUR GopDisplay: IOAV color skipped, slide unresolved\n");
        return nullptr;
    }
    /* withCapabilities is not virtual: no colour-vtable entry exists for it, so
     * it is called at fixture + slide after the prologue check. */
    uintptr_t address = kIoavColorFactoryFixture + gIoavSlide;
    if (!ioavTextLooksLive(address)) {
        printf("BALDUR GopDisplay: IOAV color factory not at %p, color stays unpublished\n",
               (void *)address);
        return nullptr;
    }
    typedef OSObject *(*Fn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, bool,
                            const OSDictionary *, const OSDictionary *, const OSDictionary *, const OSSet *);
    Fn withCapabilities = reinterpret_cast<Fn>(
        ptrauth_sign_unauthenticated(reinterpret_cast<void *>(address),
                                     ptrauth_key_function_pointer, 0));
    OSObject *color = withCapabilities(standardType, depth, encoding, range, eotf, colorimetry, wide,
                                       primaries, gamma, matrix, capabilities);
    uintptr_t vtable = color ? ioavObjectVtable(color) : 0;
    uintptr_t expected = kIoavColorVtableFixture + 16 + gIoavSlide;
    printf("BALDUR GopDisplay: IOAV color=%p vtable=%p expected=%p\n",
           (void *)color, (void *)vtable, (void *)expected);
    if (!color || vtable != expected) {
        if (color) {
            color->release();
        }
        return nullptr;
    }
    gIoavColors = gIoavColors + 1;
    return color;
}

// Optional GPU fence / trace hooks from NativeLegacyDisplay.cpp.
//
// M3 has no Adreno hardware driver archive for the SM8850P: the desktop runs
// on NativeSoftGpu + NativeSoftMetal and the GOP CPU copy path.  This archive
// therefore owns the fallback stubs unconditionally - the fence hooks report
// "not known" (so gpuWrote() always decides with the CPU copy path) and the
// trace hooks are disabled.  A future Baldur Adreno driver archive would
// define the real pair; this block is then the one to remove.
extern "C" IOReturn native_legacy_relbufinfo_notify_dispatch(void *display, uint32_t swapID,
                                                             uint64_t time1, uint64_t time2)
{
    (void)display;
    (void)swapID;
    (void)time1;
    (void)time2;
    return kIOReturnSuccess;
}

extern "C" __attribute__((weak)) bool native_adreno_fences(uint32_t *submitted, uint32_t *retired)
{
    (void)submitted;
    (void)retired;
    return false;
}

extern "C" __attribute__((weak)) bool native_adreno_fences_detail(uint32_t *a, uint32_t *b, uint32_t *c)
{
    (void)a;
    (void)b;
    (void)c;
    return false;
}

extern "C" __attribute__((weak)) bool native_adreno_surface_fence(uint64_t first_pa, uint64_t mid_pa, uint64_t last_pa, void *info)
{
    (void)first_pa;
    (void)mid_pa;
    (void)last_pa;
    (void)info;
    return false;
}

extern "C" __attribute__((weak)) void native_adreno_register_display_wake(void (*cb)(void *ctx), void *ctx)
{
    (void)cb;
    (void)ctx;
}

extern "C" __attribute__((weak)) void native_adreno_arm_display_watch(uint32_t r0Target, uint32_t r1Target,
                                                                      uint32_t globalTarget, bool useSurface)
{
    (void)r0Target;
    (void)r1Target;
    (void)globalTarget;
    (void)useSurface;
}

extern "C" __attribute__((weak)) void native_adreno_disarm_display_watch(void)
{
}

extern "C" int native_gpu_trace_enabled(void)
{
    return 0;
}

extern "C" void native_gpu_trace_record(uint32_t event, uint32_t pid, const uint64_t *values, uint32_t count)
{
    (void)event;
    (void)pid;
    (void)values;
    (void)count;
}

/* M3 weak defaults for optional Adreno/DPU hooks referenced via weak_import by
 * upstream GopFramebuffer NativeLegacyDisplay.cpp. coalesce_weak_for_fixup_chains()
 * promotes these to strong when no hardware GPU/DPU archive is linked (0 chained
 * fixup imports) and defers to real drivers automatically in M4. */
extern "C" __attribute__((weak)) void sheng_gpu_note_display_wait(void)
{
}

extern "C" __attribute__((weak)) int sheng_dpu_vblank_register(void (*cb)(void *), void *ctx)
{
    (void)cb;
    (void)ctx;
    return -1;
}

extern "C" __attribute__((weak)) void sheng_dpu_vblank_arm(bool enable)
{
    (void)enable;
}

extern "C" __attribute__((weak)) uint64_t sheng_dpu_vblank_last_abs(void)
{
    return 0;
}

extern "C" __attribute__((weak)) void sheng_display_standby_notify(bool off)
{
    (void)off;
}

extern "C" __attribute__((weak)) void sheng_display_standby_wait_awake(void)
{
}

extern "C" __attribute__((weak)) bool native_adreno_both_rings_fences(
    uint32_t *r0_sub, uint32_t *r0_hw, uint32_t *r1_sub, uint32_t *r1_hw)
{
    (void)r0_sub;
    (void)r0_hw;
    (void)r1_sub;
    (void)r1_hw;
    return false;
}

extern "C" __attribute__((weak)) bool native_adreno_ring_done_lockfree(
    uint32_t ring_done[2], uint32_t *recovery_epoch)
{
    (void)ring_done;
    (void)recovery_epoch;
    return false;
}

extern "C" __attribute__((weak)) void native_adreno_scanout_released(void)
{
}

extern "C" __attribute__((weak)) bool native_dpu_ubwc_ready(void)
{
    return false;
}

extern "C" __attribute__((weak)) void native_dpu_set_scanout_slot(unsigned slot, uint64_t physical)
{
    (void)slot;
    (void)physical;
}

extern "C" __attribute__((weak)) bool native_dpu_retain_ubwc_companion(
    uint64_t anchor_pa, IOMemoryDescriptor **out_comp,
    uint32_t *out_total_bytes, uint32_t *out_pixel_offset,
    uint32_t *out_pixel_pitch, uint32_t *out_flag_pitch)
{
    (void)anchor_pa;
    (void)out_comp;
    (void)out_total_bytes;
    (void)out_pixel_offset;
    (void)out_pixel_pitch;
    (void)out_flag_pitch;
    return false;
}

extern "C" void baldur_gop_diag(uint32_t *outRot, uint64_t *outFrames,
                                uint64_t *outTransfers, uint64_t *outRejected)
{
    unsigned rot = 0;
    PE_parse_boot_argn("baldur-rotate", &rot, sizeof(rot));
    if (outRot) *outRot = (rot == 90u || rot == 180u || rot == 270u) ? rot : 0u;
    if (outFrames) *outFrames = gFrames;
    if (outTransfers) *outTransfers = gTransfers;
    if (outRejected) *outRejected = gRejectedSurfaces;
}

extern "C" __attribute__((weak)) bool native_dpu_ubwc_companion_matches(
    uint64_t anchor_pa, const IOMemoryDescriptor *comp_desc, bool cur_active)
{
    (void)anchor_pa;
    (void)comp_desc;
    (void)cur_active;
    return false;
}
