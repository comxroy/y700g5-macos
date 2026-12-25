// SPDX-License-Identifier: BSD-2-Clause-Patent
// Y700Control — Native macOS 26/27 Liquid Glass Companion Suite for Lenovo Legion Tab Y700 Gen 5 (TB323FU)
// Combines:
//   - Menu Bar Live Telemetry (CPU/GPU Temps, SM8850P E/P Clocks, RAM%, Wi-Fi en0 Throughput & IP)
//   - Liquid Glass Control Center Popover (AW99706A Brightness, 4-Way Rotation, Quick Toggles, 1-Click OS Switch)
//   - 3-Mode Non-Activating Virtual Keyboard (Docked Landscape QWERTY, Floating Mini Terminal Bar, Portrait Full-Width)
//     backed by kernel USB HID injection (machdep.baldur_key) -> zero TCC permission, works in Password/Apple ID/IME!

import AppKit
import SwiftUI
import Darwin
import SystemConfiguration

// MARK: - Kernel Sysctl Bridge (machdep.baldur_*)

enum BaldurBridge {
    static func readString(_ name: String) -> String? {
        var size: size_t = 0
        guard sysctlbyname(name, nil, &size, nil, 0) == 0, size > 0 else { return nil }
        var buf = [CChar](repeating: 0, count: size)
        guard sysctlbyname(name, &buf, &size, nil, 0) == 0 else { return nil }
        return String(cString: buf)
    }

    static func readInt(_ name: String) -> Int32? {
        var val: Int32 = 0
        var size = MemoryLayout<Int32>.size
        guard sysctlbyname(name, &val, &size, nil, 0) == 0 else { return nil }
        return val
    }

    @discardableResult
    static func writeInt(_ name: String, _ value: Int32) -> Bool {
        var val = value
        return sysctlbyname(name, nil, nil, &val, MemoryLayout<Int32>.size) == 0
    }

    /// Injects a real hardware USB HID keystroke via kernel BaldurKbdButtons (zero Accessibility TCC needed).
    static func sendHidKey(usage: UInt8, mods: UInt8 = 0) {
        let code = Int32(0x10000) | (Int32(mods) << 8) | Int32(usage)
        writeInt("machdep.baldur_key", code)
    }

    static func sendPreset(_ preset: Int32) {
        writeInt("machdep.baldur_key", preset)
    }
}

// MARK: - Live Telemetry Model

struct TelemetrySnapshot {
    var cpuETempC: Double = 0
    var cpuPTempC: Double = 0
    var gpuTempC: Double = 0
    var thermalLevel: Int = 0
    var cpuEMHz: Int = 0
    var cpuPMHz: Int = 0
    var memUsedGB: Double = 0
    var memTotalGB: Double = 12
    var memPercent: Int = 0
    var netRxKBps: Double = 0
    var netTxKBps: Double = 0
    var wifiIP: String = "未连接"
    var brightness: Int = 55
    var rotation: Int = 90
}

@MainActor
final class Y700State: ObservableObject {
    @Published var snap = TelemetrySnapshot()
    @Published var brightnessSlider: Double = 55
    @Published var rotationDeg: Int = 90
    @Published var keyboardMode: KeyboardMode = .hidden
    @Published var shiftOn = false
    @Published var ctrlOn = false
    @Published var optOn = false
    @Published var cmdOn = false

    private var timer: Timer?
    private var prevRx: UInt64 = 0
    private var prevTx: UInt64 = 0
    private var prevNetTime: TimeInterval = 0
    var onStatusBarUpdate: ((String) -> Void)?
    var onKeyboardModeChange: ((KeyboardMode) -> Void)?

    enum KeyboardMode: String, CaseIterable {
        case hidden = "隐藏"
        case docked = "横屏全键盘"
        case miniTerm = "迷你终端栏"
        case portrait = "竖屏全宽"
    }

    init() {
        if let bl = BaldurBridge.readInt("machdep.baldur_brightness") {
            brightnessSlider = Double(max(5, min(100, Int(bl))))
        }
        if let rot = BaldurBridge.readInt("machdep.baldur_rotate") {
            rotationDeg = Int(rot)
        }
        refresh()
        timer = Timer.scheduledTimer(withTimeInterval: 1.5, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.refresh() }
        }
    }

    func setKeyboardMode(_ mode: KeyboardMode) {
        keyboardMode = mode
        onKeyboardModeChange?(mode)
    }

    func setBrightness(_ pct: Double) {
        let clamped = max(5, min(100, Int(pct.rounded())))
        brightnessSlider = Double(clamped)
        snap.brightness = clamped
        BaldurBridge.writeInt("machdep.baldur_brightness", Int32(clamped))
    }

    func setRotation(_ deg: Int) {
        // The kernel rejects cross-orientation angles (0/180) until IOMFB publishes both
        // timing modes; read the effective value back so the highlight never lies.
        BaldurBridge.writeInt("machdep.baldur_rotate", Int32(deg))
        if let rot = BaldurBridge.readInt("machdep.baldur_rotate") {
            rotationDeg = Int(rot)
            snap.rotation = Int(rot)
        }
        if keyboardMode != .hidden {
            onKeyboardModeChange?(keyboardMode)
        }
    }

    func triggerPower(_ action: Int32, title: String) {
        let alert = NSAlert()
        alert.messageText = title
        alert.informativeText = "确认立即执行此电源/系统切换操作？"
        alert.alertStyle = .warning
        alert.addButton(withTitle: "确认执行")
        alert.addButton(withTitle: "取消")
        if alert.runModal() == .alertFirstButtonReturn {
            BaldurBridge.writeInt("machdep.baldur_power", action)
        }
    }

    func tapKey(usage: UInt8, extraMods: UInt8 = 0) {
        var mods = extraMods
        if ctrlOn { mods |= 0x01 }
        if shiftOn { mods |= 0x02 }
        if optOn { mods |= 0x04 }
        if cmdOn { mods |= 0x08 }
        BaldurBridge.sendHidKey(usage: usage, mods: mods)
        if shiftOn || ctrlOn || optOn || cmdOn {
            shiftOn = false; ctrlOn = false; optOn = false; cmdOn = false
        }
    }

    func refresh() {
        var next = snap
        if let ts = BaldurBridge.readString("machdep.baldur_temp") {
            let parts = ts.split(separator: ",").compactMap { Int($0) }
            if parts.count >= 4 {
                next.cpuETempC = Double(parts[0]) / 10.0
                next.cpuPTempC = Double(parts[1]) / 10.0
                next.gpuTempC = Double(parts[2]) / 10.0
                next.thermalLevel = parts[3]
            }
        }
        if let cs = BaldurBridge.readString("machdep.baldur_cpu") {
            let parts = cs.split(separator: ",").compactMap { Int($0) }
            if parts.count >= 2 {
                next.cpuEMHz = parts[0]
                next.cpuPMHz = parts[1]
            }
        }
        if let bl = BaldurBridge.readInt("machdep.baldur_brightness") {
            next.brightness = Int(bl)
        }
        if let rot = BaldurBridge.readInt("machdep.baldur_rotate") {
            next.rotation = Int(rot)
            rotationDeg = Int(rot)
        }
        sampleMemory(&next)
        sampleNetwork(&next)
        snap = next

        let peakC = Int(max(next.cpuETempC, next.cpuPTempC).rounded())
        let peakGHz = String(format: "%.1fG", Double(max(next.cpuEMHz, next.cpuPMHz)) / 1000.0)
        let netStr = next.netRxKBps >= 1024
            ? String(format: "%.1fM", next.netRxKBps / 1024.0)
            : String(format: "%.0fK", next.netRxKBps)
        onStatusBarUpdate?(" \(peakC)° \(peakGHz) \(next.memPercent)% ↓\(netStr)")
    }

    private func sampleMemory(_ s: inout TelemetrySnapshot) {
        let total = ProcessInfo.processInfo.physicalMemory
        s.memTotalGB = Double(total) / (1024.0 * 1024.0 * 1024.0)
        var stats = vm_statistics64()
        var count = mach_msg_type_number_t(MemoryLayout<vm_statistics64>.size / MemoryLayout<integer_t>.size)
        let kr = withUnsafeMutablePointer(to: &stats) {
            $0.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
                host_statistics64(mach_host_self(), HOST_VM_INFO64, $0, &count)
            }
        }
        if kr == KERN_SUCCESS {
            let page = UInt64(max(4096, Int(getpagesize())))
            let used = (UInt64(stats.active_count) + UInt64(stats.wire_count) + UInt64(stats.compressor_page_count)) * page
            s.memUsedGB = Double(used) / (1024.0 * 1024.0 * 1024.0)
            s.memPercent = total > 0 ? Int((Double(used) / Double(total)) * 100.0) : 0
        }
    }

    private func sampleNetwork(_ s: inout TelemetrySnapshot) {
        var ifaddrPtr: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&ifaddrPtr) == 0, let first = ifaddrPtr else { return }
        defer { freeifaddrs(first) }
        var rx: UInt64 = 0, tx: UInt64 = 0
        var ipStr = "未连接"
        var cur: UnsafeMutablePointer<ifaddrs>? = first
        while let ptr = cur {
            let ifa = ptr.pointee
            let name = String(cString: ifa.ifa_name)
            if name == "en0" || name == "en1" {
                let family = ifa.ifa_addr?.pointee.sa_family
                if family == UInt8(AF_LINK), let data = ifa.ifa_data {
                    let ifd = data.assumingMemoryBound(to: if_data.self).pointee
                    rx += UInt64(ifd.ifi_ibytes)
                    tx += UInt64(ifd.ifi_obytes)
                } else if family == UInt8(AF_INET), let addr = ifa.ifa_addr {
                    var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
                    if getnameinfo(addr, socklen_t(addr.pointee.sa_len), &host, socklen_t(host.count), nil, 0, NI_NUMERICHOST) == 0 {
                        ipStr = String(cString: host)
                    }
                }
            }
            cur = ifa.ifa_next
        }
        s.wifiIP = ipStr
        let now = Date().timeIntervalSince1970
        if prevNetTime > 0 && now > prevNetTime {
            let dt = now - prevNetTime
            s.netRxKBps = rx >= prevRx ? Double(rx - prevRx) / 1024.0 / dt : 0
            s.netTxKBps = tx >= prevTx ? Double(tx - prevTx) / 1024.0 / dt : 0
        }
        prevRx = rx; prevTx = tx; prevNetTime = now
    }
}

// MARK: - Liquid Glass Material Helper

struct GlassCard<Content: View>: View {
    let content: Content
    init(@ViewBuilder content: () -> Content) { self.content = content() }
    var body: some View {
        content
            .padding(10)
            .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14, style: .continuous))
            .overlay(RoundedRectangle(cornerRadius: 14, style: .continuous).strokeBorder(.white.opacity(0.22), lineWidth: 0.75))
    }
}

struct RotOption: Identifiable {
    let id: Int
    let label: String
}

private let kRotOptions: [RotOption] = [
    RotOption(id: 0, label: "0° 竖屏"),
    RotOption(id: 90, label: "90° 横屏"),
    RotOption(id: 180, label: "180°"),
    RotOption(id: 270, label: "270°"),
]

// MARK: - Control Center Popover View

struct ControlPopoverView: View {
    @ObservedObject var state: Y700State

    var body: some View {
        VStack(spacing: 10) {
            // Header
            HStack {
                VStack(alignment: .leading, spacing: 2) {
                    Text("Y700 Gen 5 控制中心")
                        .font(.system(size: 14, weight: .semibold))
                    Text("SM8850P · 120Hz · Wi-Fi \(state.snap.wifiIP)")
                        .font(.system(size: 10))
                        .foregroundStyle(.secondary)
                }
                Spacer()
                Button(action: { BaldurBridge.writeInt("machdep.baldur_soft_blank", 1) }) {
                    Label("息屏", systemImage: "moon.fill")
                        .font(.system(size: 11, weight: .medium))
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.small)
            }

            // Telemetry Grid (ErhaiStatus style)
            GlassCard {
                VStack(spacing: 8) {
                    HStack(spacing: 10) {
                        metricTile("CPU E / P", "\(state.snap.cpuEMHz)/\(state.snap.cpuPMHz)", "MHz", "cpu")
                        metricTile("温度 E/P/G", String(format: "%.0f/%.0f/%.0f°", state.snap.cpuETempC, state.snap.cpuPTempC, state.snap.gpuTempC), "L\(state.snap.thermalLevel)", "thermometer.medium")
                    }
                    HStack(spacing: 10) {
                        metricTile("内存", String(format: "%.1f / %.0f GB", state.snap.memUsedGB, state.snap.memTotalGB), "\(state.snap.memPercent)%", "memorychip")
                        metricTile("网络 en0", String(format: "↓%.0f ↑%.0f", state.snap.netRxKBps, state.snap.netTxKBps), "KB/s", "wifi")
                    }
                }
            }

            // Brightness (AW99706A)
            GlassCard {
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        Image(systemName: "sun.max.fill").foregroundStyle(.yellow)
                        Text("硬件背光亮度").font(.system(size: 12, weight: .medium))
                        Spacer()
                        Text("\(Int(state.brightnessSlider))%").font(.system(size: 12, design: .monospaced))
                    }
                    Slider(value: Binding(
                        get: { state.brightnessSlider },
                        set: { state.setBrightness($0) }
                    ), in: 5...100, step: 1)
                }
            }

            // 3-Mode Liquid Glass Virtual Keyboard (OPPO Pad Mini style)
            GlassCard {
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        Image(systemName: "keyboard.fill").foregroundStyle(.cyan)
                        Text("Liquid Glass 虚拟键盘").font(.system(size: 12, weight: .medium))
                        Spacer()
                        Button("系统键盘") { BaldurBridge.sendPreset(1) }
                            .font(.system(size: 10)).buttonStyle(.bordered).controlSize(.mini)
                    }
                    HStack(spacing: 6) {
                        ForEach(Y700State.KeyboardMode.allCases, id: \.self) { mode in
                            Button(mode.rawValue) { state.setKeyboardMode(mode) }
                                .font(.system(size: 11, weight: state.keyboardMode == mode ? .semibold : .regular))
                                .frame(maxWidth: .infinity)
                                .padding(.vertical, 5)
                                .background(state.keyboardMode == mode ? Color.accentColor.opacity(0.35) : Color.primary.opacity(0.08),
                                            in: RoundedRectangle(cornerRadius: 8))
                                .buttonStyle(.plain)
                        }
                    }
                }
            }

            // 4-Way Rotation + Quick Controls
            GlassCard {
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        Image(systemName: "rotate.right.fill").foregroundStyle(.mint)
                        Text("四向旋屏 & 快捷控制").font(.system(size: 12, weight: .medium))
                        Spacer()
                        Button(action: { BaldurBridge.sendPreset(4) }) { Image(systemName: "speaker.wave.1.fill") }.buttonStyle(.bordered).controlSize(.mini)
                        Button(action: { BaldurBridge.sendPreset(3) }) { Image(systemName: "speaker.wave.3.fill") }.buttonStyle(.bordered).controlSize(.mini)
                        Button(action: { BaldurBridge.sendPreset(2) }) { Image(systemName: "magnifyingglass") }.buttonStyle(.bordered).controlSize(.mini)
                    }
                    HStack(spacing: 6) {
                        ForEach(kRotOptions) { opt in
                            Button(opt.label) { state.setRotation(opt.id) }
                                .font(.system(size: 11, weight: state.rotationDeg == opt.id ? .semibold : .regular))
                                .frame(maxWidth: .infinity)
                                .padding(.vertical, 5)
                                .background(state.rotationDeg == opt.id ? Color.accentColor.opacity(0.35) : Color.primary.opacity(0.08),
                                            in: RoundedRectangle(cornerRadius: 8))
                                .buttonStyle(.plain)
                        }
                    }
                    Text("屏幕模式当前固定 3040×1904：90° ↔ 270° 可切换；0°/180° 竖屏需 IOMFB 双模式（适配中）")
                        .font(.system(size: 9))
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

            // 1-Click OS Switch & Power
            GlassCard {
                HStack(spacing: 6) {
                    powerBtn("切回 Android", "arrow.triangle.2.circlepath", .blue) {
                        state.triggerPower(1, title: "重启并切回 Android / 星图菜单？")
                    }
                    powerBtn("Fastboot", "bolt.fill", .orange) {
                        state.triggerPower(2, title: "重启进入 Fastboot 模式？")
                    }
                    powerBtn("9008", "cpu.fill", .purple) {
                        state.triggerPower(3, title: "重启进入 9008 EDL 模式？")
                    }
                    powerBtn("关机", "power", .red) {
                        state.triggerPower(4, title: "立即关闭平板电源？")
                    }
                }
            }
        }
        .padding(12)
        .frame(width: 344)
        .background(.regularMaterial, in: RoundedRectangle(cornerRadius: 20, style: .continuous))
        .overlay(RoundedRectangle(cornerRadius: 20, style: .continuous).strokeBorder(.white.opacity(0.18), lineWidth: 1))
    }

    private func metricTile(_ title: String, _ value: String, _ sub: String, _ icon: String) -> some View {
        HStack(spacing: 6) {
            Image(systemName: icon).font(.system(size: 13)).foregroundStyle(.secondary).frame(width: 18)
            VStack(alignment: .leading, spacing: 1) {
                Text(title).font(.system(size: 10)).foregroundStyle(.secondary)
                HStack(alignment: .firstTextBaseline, spacing: 3) {
                    Text(value).font(.system(size: 12, weight: .semibold, design: .monospaced))
                    Text(sub).font(.system(size: 9)).foregroundStyle(.secondary)
                }
            }
            Spacer(minLength: 0)
        }
        .frame(maxWidth: .infinity)
    }

    private func powerBtn(_ title: String, _ icon: String, _ tint: Color, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            VStack(spacing: 3) {
                Image(systemName: icon).font(.system(size: 12)).foregroundStyle(tint)
                Text(title).font(.system(size: 10, weight: .medium))
            }
            .frame(maxWidth: .infinity)
            .padding(.vertical, 5)
            .background(tint.opacity(0.14), in: RoundedRectangle(cornerRadius: 8))
        }
        .buttonStyle(.plain)
    }
}

// MARK: - 3-Mode Liquid Glass Virtual Keyboard Views

struct KeySpec: Identifiable {
    let id = UUID()
    let label: String
    let usage: UInt8
    var mods: UInt8 = 0
    var weight: CGFloat = 1.0
    var kind: Kind = .normal
    enum Kind { case normal, shift, ctrl, opt, cmd, hide, switchMode }
}

struct VirtualKeyboardView: View {
    @ObservedObject var state: Y700State

    private let row1: [KeySpec] = [
        .init(label: "Esc", usage: 0x29, weight: 1.1),
        .init(label: "1", usage: 0x1e), .init(label: "2", usage: 0x1f), .init(label: "3", usage: 0x20),
        .init(label: "4", usage: 0x21), .init(label: "5", usage: 0x22), .init(label: "6", usage: 0x23),
        .init(label: "7", usage: 0x24), .init(label: "8", usage: 0x25), .init(label: "9", usage: 0x26),
        .init(label: "0", usage: 0x27), .init(label: "-", usage: 0x2d), .init(label: "=", usage: 0x2e),
        .init(label: "⌫", usage: 0x2a, weight: 1.5),
    ]
    private let row2: [KeySpec] = [
        .init(label: "Tab", usage: 0x2b, weight: 1.3),
        .init(label: "Q", usage: 0x14), .init(label: "W", usage: 0x1a), .init(label: "E", usage: 0x08),
        .init(label: "R", usage: 0x15), .init(label: "T", usage: 0x17), .init(label: "Y", usage: 0x1c),
        .init(label: "U", usage: 0x18), .init(label: "I", usage: 0x0c), .init(label: "O", usage: 0x12),
        .init(label: "P", usage: 0x13), .init(label: "[", usage: 0x2f), .init(label: "]", usage: 0x30),
        .init(label: "\\", usage: 0x31, weight: 1.2),
    ]
    private let row3: [KeySpec] = [
        .init(label: "中/英", usage: 0x2c, mods: 0x01, weight: 1.5),
        .init(label: "A", usage: 0x04), .init(label: "S", usage: 0x16), .init(label: "D", usage: 0x07),
        .init(label: "F", usage: 0x09), .init(label: "G", usage: 0x0a), .init(label: "H", usage: 0x0b),
        .init(label: "J", usage: 0x0d), .init(label: "K", usage: 0x0e), .init(label: "L", usage: 0x0f),
        .init(label: ";", usage: 0x33), .init(label: "'", usage: 0x34),
        .init(label: "↵", usage: 0x28, weight: 1.8),
    ]
    private let row4: [KeySpec] = [
        .init(label: "⇧", usage: 0, weight: 1.7, kind: .shift),
        .init(label: "Z", usage: 0x1d), .init(label: "X", usage: 0x1b), .init(label: "C", usage: 0x06),
        .init(label: "V", usage: 0x19), .init(label: "B", usage: 0x05), .init(label: "N", usage: 0x11),
        .init(label: "M", usage: 0x10), .init(label: ",", usage: 0x36), .init(label: ".", usage: 0x37),
        .init(label: "/", usage: 0x38),
        .init(label: "↑", usage: 0x52, weight: 1.1),
        .init(label: "迷你", usage: 0, weight: 1.3, kind: .switchMode),
    ]
    private let row5: [KeySpec] = [
        .init(label: "⌃", usage: 0, weight: 1.2, kind: .ctrl),
        .init(label: "⌥", usage: 0, weight: 1.2, kind: .opt),
        .init(label: "⌘", usage: 0, weight: 1.3, kind: .cmd),
        .init(label: "Space", usage: 0x2c, weight: 5.2),
        .init(label: "←", usage: 0x50, weight: 1.1),
        .init(label: "↓", usage: 0x51, weight: 1.1),
        .init(label: "→", usage: 0x4f, weight: 1.1),
        .init(label: "✕", usage: 0, weight: 1.2, kind: .hide),
    ]
    private let miniRow: [KeySpec] = [
        .init(label: "Esc", usage: 0x29), .init(label: "Tab", usage: 0x2b),
        .init(label: "^C", usage: 0x06, mods: 0x01), .init(label: "^D", usage: 0x07, mods: 0x01),
        .init(label: "↑", usage: 0x52), .init(label: "↓", usage: 0x51),
        .init(label: "←", usage: 0x50), .init(label: "→", usage: 0x4f),
        .init(label: "/", usage: 0x38), .init(label: "-", usage: 0x2d),
        .init(label: "|", usage: 0x31, mods: 0x02), .init(label: "~", usage: 0x35, mods: 0x02),
        .init(label: "↵", usage: 0x28),
        .init(label: "全键", usage: 0, weight: 1.3, kind: .switchMode),
        .init(label: "✕", usage: 0, kind: .hide),
    ]

    var body: some View {
        VStack(spacing: 6) {
            if state.keyboardMode == .miniTerm {
                keyRow(miniRow, height: 38)
            } else {
                let h: CGFloat = state.keyboardMode == .portrait ? 46 : 42
                keyRow(row1, height: h)
                keyRow(row2, height: h)
                keyRow(row3, height: h)
                keyRow(row4, height: h)
                keyRow(row5, height: h)
            }
        }
        .padding(10)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 20, style: .continuous))
        .overlay(RoundedRectangle(cornerRadius: 20, style: .continuous).strokeBorder(.white.opacity(0.28), lineWidth: 1))
        .padding(4)
    }

    private func keyRow(_ keys: [KeySpec], height: CGFloat) -> some View {
        HStack(spacing: 5) {
            ForEach(keys) { spec in
                let active = isActive(spec.kind)
                Button(action: { press(spec) }) {
                    Text(spec.label)
                        .font(.system(size: spec.label.count > 2 ? 12 : 15, weight: .medium, design: .rounded))
                        .frame(maxWidth: .infinity, minHeight: height, maxHeight: height)
                        .background(active ? Color.accentColor.opacity(0.55) : Color.white.opacity(0.16),
                                    in: RoundedRectangle(cornerRadius: 10, style: .continuous))
                        .overlay(RoundedRectangle(cornerRadius: 10, style: .continuous).strokeBorder(.white.opacity(0.22), lineWidth: 0.6))
                }
                .buttonStyle(.plain)
                .layoutPriority(Double(spec.weight))
                .frame(minWidth: 28 * spec.weight)
            }
        }
    }

    private func isActive(_ kind: KeySpec.Kind) -> Bool {
        switch kind {
        case .shift: return state.shiftOn
        case .ctrl:  return state.ctrlOn
        case .opt:   return state.optOn
        case .cmd:   return state.cmdOn
        default:     return false
        }
    }

    private func press(_ spec: KeySpec) {
        switch spec.kind {
        case .shift: state.shiftOn.toggle()
        case .ctrl:  state.ctrlOn.toggle()
        case .opt:   state.optOn.toggle()
        case .cmd:   state.cmdOn.toggle()
        case .hide:  state.setKeyboardMode(.hidden)
        case .switchMode:
            state.setKeyboardMode(state.keyboardMode == .miniTerm ? .docked : .miniTerm)
        case .normal:
            state.tapKey(usage: spec.usage, extraMods: spec.mods)
        }
    }
}

// MARK: - Non-Activating Floating Keyboard Panel

final class FloatingKeyboardPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

final class ControlCenterPanel: NSPanel {
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { false }
}

// MARK: - App Delegate

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    private var statusItem: NSStatusItem!
    private var controlPanel: ControlCenterPanel?
    private var controlHost: NSHostingController<ControlPopoverView>?
    private var state: Y700State!
    private var kbdPanel: FloatingKeyboardPanel?

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.accessory)
        state = Y700State()

        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
        if let btn = statusItem.button {
            btn.image = NSImage(systemSymbolName: "ipad.landscape", accessibilityDescription: "Y700")
            btn.imagePosition = .imageLeading
            btn.font = NSFont.monospacedDigitSystemFont(ofSize: 11, weight: .medium)
            btn.title = " Y700"
            btn.action = #selector(togglePopover)
            btn.target = self
        }

        state.onStatusBarUpdate = { [weak self] text in
            self?.statusItem.button?.title = text
        }
        state.onKeyboardModeChange = { [weak self] mode in
            self?.updateKeyboardPanel(mode)
        }
    }

    @objc private func togglePopover() {
        if let panel = controlPanel, panel.isVisible {
            panel.orderOut(nil)
            return
        }
        state.refresh()
        showControlPanel()
    }

    /// The old NSPopover was anchored to the status item and slid above the top edge of
    /// this 3040x1904 display, clipping the header. A plain panel placed inside
    /// NSScreen.visibleFrame always stays fully on-screen.
    private func showControlPanel() {
        guard let screen = NSScreen.main ?? NSScreen.screens.first else { return }
        if controlPanel == nil {
            let host = NSHostingController(rootView: ControlPopoverView(state: state))
            let panel = ControlCenterPanel(
                contentRect: NSRect(x: 0, y: 0, width: 368, height: 640),
                styleMask: [.borderless, .nonactivatingPanel, .fullSizeContentView],
                backing: .buffered,
                defer: false
            )
            panel.isFloatingPanel = true
            panel.level = .floating
            panel.isOpaque = false
            panel.backgroundColor = .clear
            panel.hasShadow = true
            panel.hidesOnDeactivate = false
            panel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
            panel.contentViewController = host
            controlHost = host
            controlPanel = panel
        }
        guard let panel = controlPanel, let host = controlHost else { return }
        host.view.layoutSubtreeIfNeeded()
        let fitting = host.view.fittingSize
        let width = fitting.width > 200 ? fitting.width : 368
        let height = fitting.height > 200 ? fitting.height : 640
        let vf = screen.visibleFrame
        let w = min(width, vf.width - 16)
        let h = min(height, vf.height - 16)
        let x = min(max(vf.minX + 8, vf.maxX - w - 12), vf.maxX - w - 8)
        let y = max(vf.minY + 8, vf.maxY - h - 8)
        panel.setFrame(NSRect(x: x, y: y, width: w, height: h), display: true)
        panel.makeKeyAndOrderFront(nil)
    }

    private func updateKeyboardPanel(_ mode: Y700State.KeyboardMode) {
        if mode == .hidden {
            kbdPanel?.orderOut(nil)
            return
        }
        guard let screen = NSScreen.main ?? NSScreen.screens.first else { return }
        let vf = screen.visibleFrame
        let size: NSSize
        let origin: NSPoint
        switch mode {
        case .miniTerm:
            size = NSSize(width: min(vf.width - 40, 720), height: 66)
            origin = NSPoint(x: vf.midX - size.width / 2, y: vf.minY + 24)
        case .portrait:
            size = NSSize(width: vf.width - 16, height: 286)
            origin = NSPoint(x: vf.minX + 8, y: vf.minY + 8)
        case .docked, .hidden:
            size = NSSize(width: min(vf.width - 32, 920), height: 266)
            origin = NSPoint(x: vf.midX - size.width / 2, y: vf.minY + 12)
        }

        if kbdPanel == nil {
            let p = FloatingKeyboardPanel(
                contentRect: NSRect(origin: origin, size: size),
                styleMask: [.nonactivatingPanel, .borderless, .fullSizeContentView],
                backing: .buffered,
                defer: false
            )
            p.level = .floating
            p.isOpaque = false
            p.backgroundColor = .clear
            p.hasShadow = true
            p.isMovableByWindowBackground = true
            p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
            p.contentViewController = NSHostingController(rootView: VirtualKeyboardView(state: state))
            kbdPanel = p
        }
        kbdPanel?.setFrame(NSRect(origin: origin, size: size), display: true, animate: true)
        kbdPanel?.orderFrontRegardless()
    }
}

@main
@MainActor
struct Y700ControlMain {
    static func main() {
        let app = NSApplication.shared
        let delegate = AppDelegate()
        app.delegate = delegate
        app.run()
    }
}
