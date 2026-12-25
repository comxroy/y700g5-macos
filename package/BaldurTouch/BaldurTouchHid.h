// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standard HID 1.11 Absolute Pointer + Left/Right Button + Wheel + AC Pan descriptor,
// display rotation mapping (M4.5-CONTRACT.md §1.4), and desktop gesture state machine.
#pragma once
#include <stdint.h>

namespace baldurtouch {

// Vendor 0x1af4 / Product 0x5054 so IOHIDEventDriver claims the pointer directly.
constexpr uint32_t kVendorId = 0x1af4u;
constexpr uint32_t kProductId = 0x5054u;
constexpr uint32_t kLocationId = 0x42445400u;

constexpr int32_t kPanelWidth = 1904;
constexpr int32_t kPanelHeight = 3040;
constexpr int32_t kHidLogicalMax = 32767;

constexpr uint8_t kReportId = 1u;
constexpr unsigned kPointerBytes = 8u;
constexpr uint8_t kBtnLeft = 1u << 0;
constexpr uint8_t kBtnRight = 1u << 1;

// HID 1.11 Absolute Pointer + Left/Right Buttons + Vertical Wheel + Horizontal AC Pan:
//   byte 0: Report ID (1)
//   byte 1: Buttons (bit 0 = Left, bit 1 = Right, bits 2..7 = padding)
//   byte 2..3: X (LE16, 0..32767, Absolute)
//   byte 4..5: Y (LE16, 0..32767, Absolute)
//   byte 6: Wheel (-127..127, Relative)
//   byte 7: AC Pan (-127..127, Relative)
constexpr uint8_t kTouchDescriptorBytes[] = {
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x02,        // Usage (Mouse)
    0xa1, 0x01,        // Collection (Application)
    0x85, kReportId,   //   Report ID (1)
    0x09, 0x01,        //   Usage (Pointer)
    0xa1, 0x00,        //   Collection (Physical)
    0x05, 0x09,        //     Usage Page (Button)
    0x19, 0x01,        //     Usage Minimum (1)
    0x29, 0x02,        //     Usage Maximum (2)
    0x15, 0x00,        //     Logical Minimum (0)
    0x25, 0x01,        //     Logical Maximum (1)
    0x95, 0x02,        //     Report Count (2)
    0x75, 0x01,        //     Report Size (1)
    0x81, 0x02,        //     Input (Data, Variable, Absolute)
    0x95, 0x01,        //     Report Count (1)
    0x75, 0x06,        //     Report Size (6)
    0x81, 0x03,        //     Input (Constant, Variable, Absolute)
    0x05, 0x01,        //     Usage Page (Generic Desktop)
    0x09, 0x30,        //     Usage (X)
    0x09, 0x31,        //     Usage (Y)
    0x15, 0x00,        //     Logical Minimum (0)
    0x26, 0xff, 0x7f,  //     Logical Maximum (32767)
    0x75, 0x10,        //     Report Size (16)
    0x95, 0x02,        //     Report Count (2)
    0x81, 0x02,        //     Input (Data, Variable, Absolute)
    0x09, 0x38,        //     Usage (Wheel)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7f,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0x05, 0x0c,        //     Usage Page (Consumer)
    0x0a, 0x38, 0x02,  //     Usage (AC Pan)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7f,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0xc0,              //   End Collection (Physical)
    0xc0               // End Collection (Application)
};

struct TouchDescriptor {
    const uint8_t *bytes;
    unsigned length;
};

constexpr TouchDescriptor kTouchDescriptor = {
    kTouchDescriptorBytes,
    static_cast<unsigned>(sizeof(kTouchDescriptorBytes))
};

struct LogicalPoint {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
};

inline uint32_t normalizeRotation(uint32_t deg)
{
    switch (deg % 360u) {
    case 90u:  return 90u;
    case 180u: return 180u;
    case 270u: return 270u;
    default:   return 0u;
    }
}

// Physical portrait (px in [0, 1903], py in [0, 3039]) -> rotated logical screen coordinates.
// Matches M4.5-CONTRACT.md §1.4 inverse of BaldurGopDisplay scanout rotation.
inline LogicalPoint rotateTouchPoint(uint32_t degrees, int32_t px, int32_t py)
{
    if (px < 0) px = 0;
    if (px >= kPanelWidth) px = kPanelWidth - 1;
    if (py < 0) py = 0;
    if (py >= kPanelHeight) py = kPanelHeight - 1;

    switch (normalizeRotation(degrees)) {
    case 90u:
        return { (kPanelHeight - 1) - py, px, kPanelHeight, kPanelWidth };
    case 180u:
        return { (kPanelWidth - 1) - px, (kPanelHeight - 1) - py, kPanelWidth, kPanelHeight };
    case 270u:
        return { py, (kPanelWidth - 1) - px, kPanelHeight, kPanelWidth };
    default:
        return { px, py, kPanelWidth, kPanelHeight };
    }
}

inline uint16_t scaleToHid(int32_t v, int32_t size)
{
    if (size < 2) {
        return 0u;
    }
    if (v < 0) {
        v = 0;
    }
    if (v > size - 1) {
        v = size - 1;
    }
    return static_cast<uint16_t>((static_cast<uint64_t>(v) * static_cast<uint64_t>(kHidLogicalMax)) /
                                 static_cast<uint64_t>(size - 1));
}

struct PointerEvent {
    uint8_t buttons;
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    int8_t wheel;
    int8_t pan;
};

inline void encodePointerReport(const PointerEvent &ev, uint8_t out[kPointerBytes])
{
    const uint16_t hx = scaleToHid(ev.x, ev.width);
    const uint16_t hy = scaleToHid(ev.y, ev.height);
    out[0] = kReportId;
    out[1] = ev.buttons;
    out[2] = static_cast<uint8_t>(hx & 0xffu);
    out[3] = static_cast<uint8_t>(hx >> 8);
    out[4] = static_cast<uint8_t>(hy & 0xffu);
    out[5] = static_cast<uint8_t>(hy >> 8);
    out[6] = static_cast<uint8_t>(ev.wheel);
    out[7] = static_cast<uint8_t>(ev.pan);
}

struct GestureContact {
    uint8_t id;
    bool palm;
    int32_t x;
    int32_t y;
};

struct GestureConfig {
    bool gestures = true;
    int32_t slopPx = 16;
    int32_t scrollPx = 9;
    uint32_t longPressMs = 480u;
    uint32_t twoFingerTapMs = 240u;
    int32_t twoFingerTapSlopPx = 28;
    int32_t jitterDeadzonePx = 2;
};

struct GestureOut {
    PointerEvent events[4];
    unsigned count = 0;

    void push(uint8_t buttons, int32_t x, int32_t y, int32_t w, int32_t h, int8_t wheel = 0, int8_t pan = 0)
    {
        if (count < 4u) {
            events[count++] = PointerEvent{buttons, x, y, w, h, wheel, pan};
        }
    }
};

enum class GestureState : uint8_t {
    Idle = 0,
    SinglePending,
    Dragging,
    RightClicked,
    Scrolling,
    DirectDown,
    PalmBlocked,
};

struct GestureMachine {
    GestureConfig cfg{};
    GestureState state = GestureState::Idle;
    uint8_t primaryId = 0;
    int32_t anchorX = 0;
    int32_t anchorY = 0;
    int32_t lastX = 0;
    int32_t lastY = 0;
    int32_t width = kPanelWidth;
    int32_t height = kPanelHeight;
    uint64_t downMs = 0;
    uint64_t twoFingerDownMs = 0;
    int32_t twoFingerAnchorX = 0;
    int32_t twoFingerAnchorY = 0;
    int32_t prevMidX = 0;
    int32_t prevMidY = 0;
    int32_t accumX = 0;
    int32_t accumY = 0;
    bool twoFingerMoved = false;
    bool twoFingerTapEligible = false;
};

inline void gestureReset(GestureMachine &g, const GestureConfig &cfg, int32_t w, int32_t h)
{
    g = GestureMachine{};
    g.cfg = cfg;
    g.width = w;
    g.height = h;
    g.lastX = w / 2;
    g.lastY = h / 2;
}

inline int8_t consumeScrollAxis(int32_t &accum, int32_t step)
{
    if (step <= 0) {
        return 0;
    }
    int32_t ticks = accum / step;
    if (!ticks) {
        return 0;
    }
    accum -= ticks * step;
    if (ticks > 127) {
        ticks = 127;
    } else if (ticks < -127) {
        ticks = -127;
    }
    return static_cast<int8_t>(ticks);
}

inline void filterCoord(int32_t rawX, int32_t rawY, int32_t lastX, int32_t lastY,
                        int32_t deadzone, int32_t &outX, int32_t &outY)
{
    const int32_t dx = rawX - lastX;
    const int32_t dy = rawY - lastY;
    const int32_t adx = dx < 0 ? -dx : dx;
    const int32_t ady = dy < 0 ? -dy : dy;
    if (adx <= deadzone && ady <= deadzone) {
        outX = lastX;
        outY = lastY;
    } else if (adx <= deadzone * 3 && ady <= deadzone * 3) {
        outX = (lastX + rawX * 3) / 4;
        outY = (lastY + rawY * 3) / 4;
    } else {
        outX = rawX;
        outY = rawY;
    }
}

inline void gestureUpdate(GestureMachine &g, const GestureContact *contacts, unsigned count,
                          uint64_t nowMs, GestureOut &out)
{
    out.count = 0;

    // Palm rejection: >=5 simultaneous contacts or explicit palm flag cancels active gesture.
    bool hasPalm = (count >= 5u);
    for (unsigned i = 0; !hasPalm && i < count; ++i) {
        if (contacts[i].palm) {
            hasPalm = true;
        }
    }
    if (hasPalm) {
        if (g.state == GestureState::Dragging || g.state == GestureState::RightClicked ||
            g.state == GestureState::DirectDown) {
            out.push(0u, g.lastX, g.lastY, g.width, g.height);
        }
        g.state = GestureState::PalmBlocked;
        g.twoFingerTapEligible = false;
        return;
    }
    if (g.state == GestureState::PalmBlocked) {
        if (count == 0u) {
            g.state = GestureState::Idle;
        }
        return;
    }

    if (!g.cfg.gestures) {
        if (count == 0u) {
            if (g.state == GestureState::DirectDown) {
                out.push(0u, g.lastX, g.lastY, g.width, g.height);
                g.state = GestureState::Idle;
            }
            return;
        }
        const int32_t x = contacts[0].x;
        const int32_t y = contacts[0].y;
        if (g.state != GestureState::DirectDown) {
            out.push(0u, x, y, g.width, g.height);
            out.push(kBtnLeft, x, y, g.width, g.height);
            g.state = GestureState::DirectDown;
        } else if (x != g.lastX || y != g.lastY) {
            out.push(kBtnLeft, x, y, g.width, g.height);
        }
        g.lastX = x;
        g.lastY = y;
        return;
    }

    if (count == 0u) {
        switch (g.state) {
        case GestureState::SinglePending:
            out.push(kBtnLeft, g.anchorX, g.anchorY, g.width, g.height);
            out.push(0u, g.anchorX, g.anchorY, g.width, g.height);
            break;
        case GestureState::Dragging:
        case GestureState::RightClicked:
        case GestureState::DirectDown:
            out.push(0u, g.lastX, g.lastY, g.width, g.height);
            break;
        case GestureState::Scrolling:
            if (g.twoFingerTapEligible && !g.twoFingerMoved &&
                nowMs >= g.twoFingerDownMs && (nowMs - g.twoFingerDownMs) <= g.cfg.twoFingerTapMs) {
                out.push(0u, g.twoFingerAnchorX, g.twoFingerAnchorY, g.width, g.height);
                out.push(kBtnRight, g.twoFingerAnchorX, g.twoFingerAnchorY, g.width, g.height);
                out.push(0u, g.twoFingerAnchorX, g.twoFingerAnchorY, g.width, g.height);
                g.lastX = g.twoFingerAnchorX;
                g.lastY = g.twoFingerAnchorY;
            } else {
                out.push(0u, g.lastX, g.lastY, g.width, g.height);
            }
            break;
        case GestureState::Idle:
        case GestureState::PalmBlocked:
            break;
        }
        g.state = GestureState::Idle;
        g.primaryId = 0;
        g.accumX = 0;
        g.accumY = 0;
        g.twoFingerMoved = false;
        g.twoFingerTapEligible = false;
        return;
    }

    if (count >= 2u) {
        const int32_t midX = (contacts[0].x + contacts[1].x) / 2;
        const int32_t midY = (contacts[0].y + contacts[1].y) / 2;
        if (g.state != GestureState::Scrolling) {
            const bool fromIdleOrFreshSingle =
                (g.state == GestureState::Idle) ||
                (g.state == GestureState::SinglePending && nowMs >= g.downMs && (nowMs - g.downMs) <= 120u);
            if (g.state == GestureState::Dragging || g.state == GestureState::RightClicked ||
                g.state == GestureState::DirectDown) {
                out.push(0u, g.lastX, g.lastY, g.width, g.height);
            }
            g.state = GestureState::Scrolling;
            g.twoFingerDownMs = nowMs;
            g.twoFingerAnchorX = midX;
            g.twoFingerAnchorY = midY;
            g.prevMidX = midX;
            g.prevMidY = midY;
            g.accumX = 0;
            g.accumY = 0;
            g.twoFingerMoved = false;
            g.twoFingerTapEligible = (count == 2u) && fromIdleOrFreshSingle;
            return;
        }
        const int32_t totalDx = midX - g.twoFingerAnchorX;
        const int32_t totalDy = midY - g.twoFingerAnchorY;
        const int64_t tapSlopSq = static_cast<int64_t>(g.cfg.twoFingerTapSlopPx) * g.cfg.twoFingerTapSlopPx;
        if (static_cast<int64_t>(totalDx) * totalDx + static_cast<int64_t>(totalDy) * totalDy > tapSlopSq) {
            g.twoFingerMoved = true;
            g.twoFingerTapEligible = false;
        }
        g.accumX += (midX - g.prevMidX);
        g.accumY += (midY - g.prevMidY);
        g.prevMidX = midX;
        g.prevMidY = midY;

        const int8_t pan = consumeScrollAxis(g.accumX, g.cfg.scrollPx);
        const int8_t wheel = consumeScrollAxis(g.accumY, g.cfg.scrollPx);
        if (wheel != 0 || pan != 0) {
            g.twoFingerMoved = true;
            g.twoFingerTapEligible = false;
            out.push(0u, g.lastX, g.lastY, g.width, g.height, wheel, pan);
        }
        return;
    }

    // Single finger active (count == 1)
    const GestureContact &c = contacts[0];
    if (g.state == GestureState::Scrolling) {
        // One finger lifted during a two-finger gesture: wait for full release instead of
        // spawning a phantom single-finger tap.
        return;
    }
    if (g.state == GestureState::Idle) {
        g.state = GestureState::SinglePending;
        g.primaryId = c.id;
        g.anchorX = c.x;
        g.anchorY = c.y;
        g.lastX = c.x;
        g.lastY = c.y;
        g.downMs = nowMs;
        out.push(0u, c.x, c.y, g.width, g.height);
        return;
    }

    if (g.state == GestureState::SinglePending) {
        const int32_t dx = c.x - g.anchorX;
        const int32_t dy = c.y - g.anchorY;
        const int64_t distSq = static_cast<int64_t>(dx) * dx + static_cast<int64_t>(dy) * dy;
        const int64_t slopSq = static_cast<int64_t>(g.cfg.slopPx) * g.cfg.slopPx;

        if (distSq > slopSq) {
            g.state = GestureState::Dragging;
            out.push(kBtnLeft, g.anchorX, g.anchorY, g.width, g.height);
            out.push(kBtnLeft, c.x, c.y, g.width, g.height);
            g.lastX = c.x;
            g.lastY = c.y;
        } else if (nowMs >= g.downMs && (nowMs - g.downMs) >= g.cfg.longPressMs) {
            g.state = GestureState::RightClicked;
            out.push(kBtnRight, g.anchorX, g.anchorY, g.width, g.height);
            g.lastX = g.anchorX;
            g.lastY = g.anchorY;
        } else {
            g.lastX = c.x;
            g.lastY = c.y;
        }
        return;
    }

    if (g.state == GestureState::Dragging) {
        int32_t fx = c.x, fy = c.y;
        filterCoord(c.x, c.y, g.lastX, g.lastY, g.cfg.jitterDeadzonePx, fx, fy);
        if (fx != g.lastX || fy != g.lastY) {
            out.push(kBtnLeft, fx, fy, g.width, g.height);
            g.lastX = fx;
            g.lastY = fy;
        }
        return;
    }
}

inline void gestureTick(GestureMachine &g, uint64_t nowMs, GestureOut &out)
{
    out.count = 0;
    if (g.cfg.gestures && g.state == GestureState::SinglePending &&
        nowMs >= g.downMs && (nowMs - g.downMs) >= g.cfg.longPressMs) {
        g.state = GestureState::RightClicked;
        out.push(kBtnRight, g.anchorX, g.anchorY, g.width, g.height);
        g.lastX = g.anchorX;
        g.lastY = g.anchorY;
    }
}

// ---- Standard HID 1.11 Multi-Touch Digitizer / Touch Screen (mode=3) ----
// 8 logical Finger collections (Usage Page 0x0D / Usage 0x04) for macOS 27.3
// direct-touch routing when paired with IOMobileFramebuffer IOMFBUUID.
// TB323FU 8.8-inch panel (1904x3040 @ 408 dpi): ~118.5 mm x 189.3 mm (0.1 mm units).
constexpr uint32_t kScreenVendorId = 0x1af4u;
constexpr uint32_t kScreenProductId = 0x5453u;
constexpr uint32_t kScreenLocationId = 0x42445453u;
constexpr unsigned kScreenSlots = 8u;
constexpr unsigned kScreenSlotBytes = 6u;
constexpr unsigned kScreenReportBytes = 1u + kScreenSlots * kScreenSlotBytes;  // 49 bytes
constexpr uint8_t kScreenReportId = 1u;
constexpr int32_t kScreenPhysShortTenthsMm = 1185;
constexpr int32_t kScreenPhysLongTenthsMm = 1893;

constexpr uint8_t kSlotTip = 0x01u;
constexpr uint8_t kSlotInRange = 0x02u;
constexpr uint8_t kSlotValid = 0x04u;
constexpr uint8_t kSlotUntouch = 0x08u;

struct ScreenDescriptor {
    uint8_t bytes[768];
    unsigned length;
};

constexpr ScreenDescriptor makeScreenDescriptor(int32_t physW, int32_t physH)
{
    ScreenDescriptor d = {};
    unsigned n = 0;
    auto item = [&](uint8_t tag, int32_t value, unsigned size) {
        d.bytes[n++] = uint8_t(tag | size);
        for (unsigned i = 0; i < size; ++i) {
            d.bytes[n++] = uint8_t(uint32_t(value) >> (8u * i));
        }
    };
    item(0x04, 0x0d, 1); item(0x08, 0x04, 1);           // Usage Page (Digitizer), Usage (Touch Screen)
    item(0xa0, 0x01, 1);                                // Collection (Application)
    item(0x84, kScreenReportId, 1);                     //   Report ID (1)
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        item(0x04, 0x0d, 1); item(0x08, 0x22, 1);       //   Usage Page (Digitizer), Usage (Finger)
        item(0xa0, 0x02, 1);                            //   Collection (Logical)
        item(0x64, 0, 1); item(0x54, 0, 1);             //     Unit (none), Unit Exponent (0)
        item(0x34, 0, 1); item(0x44, 0, 1);             //     Physical 0..0
        item(0x08, 0x42, 1); item(0x08, 0x32, 1);       //     Tip Switch, In Range
        item(0x08, 0x47, 1); item(0x08, 0x34, 1);       //     Touch Valid, Untouch
        item(0x14, 0, 1); item(0x24, 1, 1);             //     Logical 0..1
        item(0x74, 1, 1); item(0x94, 4, 1); item(0x80, 0x02, 1);
        item(0x94, 4, 1); item(0x80, 0x03, 1);          //     4-bit padding
        item(0x08, 0x51, 1);                            //     Contact Identifier
        item(0x24, 255, 2);
        item(0x74, 8, 1); item(0x94, 1, 1); item(0x80, 0x02, 1);
        item(0x04, 0x01, 1);                            //     Usage Page (Generic Desktop)
        item(0x24, kHidLogicalMax, 2);                  //     Logical 0..32767
        item(0x64, 0x11, 1); item(0x54, 0x0e, 1);       //     SI linear cm, exp -2 (0.1 mm)
        item(0x74, 16, 1); item(0x94, 1, 1);
        item(0x44, physW, 2); item(0x08, 0x30, 1);      //     Physical X, Usage (X)
        item(0x80, 0x02, 1);
        item(0x44, physH, 2); item(0x08, 0x31, 1);      //     Physical Y, Usage (Y)
        item(0x80, 0x02, 1);
        d.bytes[n++] = 0xc0;                            //   End Collection (Logical)
    }
    d.bytes[n++] = 0xc0;                                // End Collection (Application)
    d.length = n;
    return d;
}

constexpr ScreenDescriptor kScreenDescriptorLandscape =
    makeScreenDescriptor(kScreenPhysLongTenthsMm, kScreenPhysShortTenthsMm);
constexpr ScreenDescriptor kScreenDescriptorPortrait =
    makeScreenDescriptor(kScreenPhysShortTenthsMm, kScreenPhysLongTenthsMm);

struct ScreenSlot {
    uint8_t flags;
    uint8_t contact;
    uint16_t x;
    uint16_t y;
};

inline void encodeScreenReport(const ScreenSlot slots[kScreenSlots], uint8_t out[kScreenReportBytes])
{
    out[0] = kScreenReportId;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        uint8_t *p = out + 1u + s * kScreenSlotBytes;
        p[0] = uint8_t(slots[s].flags & 0x0fu);
        p[1] = slots[s].contact;
        p[2] = uint8_t(slots[s].x & 0xffu);
        p[3] = uint8_t(slots[s].x >> 8);
        p[4] = uint8_t(slots[s].y & 0xffu);
        p[5] = uint8_t(slots[s].y >> 8);
    }
}

enum class NativeSlotState : uint8_t { Free = 0, Touching, Lifting };

struct NativeSlotRec {
    NativeSlotState state = NativeSlotState::Free;
    uint8_t track = 0;
    uint16_t x = 0;
    uint16_t y = 0;
};

struct NativeTouchRouter {
    NativeSlotRec slot[kScreenSlots];
    bool blocked = false;
};

struct NativeTouchOut {
    unsigned count = 0;
    uint8_t report[2][kScreenReportBytes];
};

inline void nativeTouchCancel(NativeTouchRouter &r, NativeTouchOut &o)
{
    o.count = 0;
    ScreenSlot a[kScreenSlots] = {};
    ScreenSlot b[kScreenSlots] = {};
    bool any = false;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        if (r.slot[s].state != NativeSlotState::Touching) {
            continue;
        }
        any = true;
        a[s] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch),
                          uint8_t(s + 1u), r.slot[s].x, r.slot[s].y};
        b[s] = ScreenSlot{kSlotValid, uint8_t(s + 1u), r.slot[s].x, r.slot[s].y};
    }
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        r.slot[s] = NativeSlotRec{};
    }
    r.blocked = false;
    if (any) {
        encodeScreenReport(a, o.report[o.count++]);
        encodeScreenReport(b, o.report[o.count++]);
    }
}

inline void nativeTouchUpdate(NativeTouchRouter &r, const GestureContact *contacts, unsigned n,
                              int32_t logicalW, int32_t logicalH, NativeTouchOut &o)
{
    o.count = 0;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        if (r.slot[s].state == NativeSlotState::Lifting) {
            r.slot[s] = NativeSlotRec{};
        }
    }
    if (r.blocked) {
        if (n == 0u) {
            r.blocked = false;
        }
        return;
    }
    bool palmHit = (n >= 5u);
    for (unsigned i = 0; !palmHit && i < n; ++i) {
        if (contacts[i].palm) {
            palmHit = true;
        }
    }
    if (palmHit) {
        nativeTouchCancel(r, o);
        r.blocked = (n > 0u);
        return;
    }

    ScreenSlot out[kScreenSlots] = {};
    bool send = false;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        NativeSlotRec &k = r.slot[s];
        if (k.state != NativeSlotState::Touching) {
            continue;
        }
        const GestureContact *found = nullptr;
        for (unsigned i = 0; i < n && !found; ++i) {
            if (!contacts[i].palm && contacts[i].id == k.track) {
                found = &contacts[i];
            }
        }
        send = true;
        if (found) {
            k.x = scaleToHid(found->x, logicalW);
            k.y = scaleToHid(found->y, logicalH);
            out[s] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid), uint8_t(s + 1u), k.x, k.y};
        } else {
            out[s] = ScreenSlot{kSlotValid, uint8_t(s + 1u), k.x, k.y};
            k.state = NativeSlotState::Lifting;
        }
    }
    for (unsigned i = 0; i < n; ++i) {
        if (contacts[i].palm) {
            continue;
        }
        bool known = false;
        for (unsigned s = 0; s < kScreenSlots; ++s) {
            if (r.slot[s].state != NativeSlotState::Free && r.slot[s].track == contacts[i].id) {
                known = true;
                break;
            }
        }
        if (known) {
            continue;
        }
        unsigned s = 0;
        while (s < kScreenSlots && r.slot[s].state != NativeSlotState::Free) {
            ++s;
        }
        if (s == kScreenSlots) {
            continue;
        }
        NativeSlotRec &k = r.slot[s];
        k.state = NativeSlotState::Touching;
        k.track = contacts[i].id;
        k.x = scaleToHid(contacts[i].x, logicalW);
        k.y = scaleToHid(contacts[i].y, logicalH);
        out[s] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid), uint8_t(s + 1u), k.x, k.y};
        send = true;
    }
    if (send) {
        encodeScreenReport(out, o.report[o.count++]);
    }
}

inline bool isCanonicalUuid(const char *u)
{
    if (!u) {
        return false;
    }
    for (unsigned i = 0; i < 36u; ++i) {
        const char c = u[i];
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return u[36] == '\0';
}

}  // namespace baldurtouch
