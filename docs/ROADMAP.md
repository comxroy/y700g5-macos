# 里程碑与进度追踪（ROADMAP）

## 总览

| 阶段 | 名称 | 状态 | 验收门禁（Done 标准） |
| :---: | :--- | :---: | :--- |
| **M0** | 只读摸底、9008 备份与 `uefi_a` 解包 | ✅ 已完成 | 1. ✅ 2026-12-20 通过短边 USB-C 9008 完成 `ZUXOS 2.0.12.088` 全 6 LUN GPT + 22 个关键分区（372 MiB）只读备份及 SHA-256 清单；2. ✅ 确认原厂 `abl_a.img` 支持无门控 `efisp` GBL 加载链并核验锁定版 `generic_superfastboot_prc.efi`（`6.2.192-mod2`）；3. ✅ 解包本机 `uefi_a.img` 与 `xbl_config_a.img` 核实完整内存/寄存器/面板参数 |
| **M1** | 攻克骨头一：`baldurPkg` UEFI 点亮 `UniXNU` 菜单 | ✅ 已完成 | 1. ✅ Step A 验证 `efisp` GBL + `boot_b` 备份后原厂 Android 绿标正常开机；2. ✅ 解决 5 项底层硬坑（AVB/vbmeta 原厂结构保留、relocatable ARM64 BootShim、BaldurSec `x0` FDT 交接、`UNCACHED_UNBUFFERED_XN` 显存直写、零高通闭源 DXE）；3. ✅ 2026-12-20 真机屏幕 `1904×3040` 清晰点亮 `UniXNU Phase 1` 图形菜单并成功挂载 `\EFI\UniXNU\unixnu.toml`，且已验证 5 秒一键恢复原厂 Android |
| **M2** | Phase 2 UEFI + 4 KiB XNU 启动与日志闭环 | ✅ 已完成 | 1. ✅ Phase 2 嵌入式 Payload UEFI + 纯开源实体按键 + `DarwinBoot` LZMA 解压 + 13 GiB 高端 DDR 映射；2. ✅ `baldur` UniXNU 设备仓、SM8850P SoC 层与 182 个 macOS 27.3 内核补丁；3. ✅ GitHub Actions `macos-26` 云端产出 0 chained-fixup imports 预链接内核（`24 MiB LZMA -> 142.7 MiB`）；4. ✅ 2026-12-20 真机首次裸机拉起 macOS 27.3（`26C5035r`）arm64e 4 KiB XNU，零 panic 跑通 `VM bootstrap`（8G zones / 13G compressor）→ `IONVRAM` / IOKit → `4096 pages adopted` → `vm swapout/GC threads` → `bsd_init` (`lockdown_mode`) 与底部原生进度条 |
| **M3** | 首次进入 macOS 27.3 桌面（软渲） | 🟡 临门一脚 | 1. ✅ `BaldurUfs`（SM8850P `apps-smmu 0x200000` / 81 CB）+ `BaldurSourceStorage`（VerifiedRoot）+ XNU `0013`/`0014` 补丁；2. ✅ `BaldurMacos27Services` + `BaldurGopDisplay` + `BaldurSoftMetal` + SM8850P `BaldurUsbCdc` SMMU SID `0x40` bypass 修复；3. ✅ 云端 `macos-26` M3 内核预链接（Run `50620435106`）与 Stage-2 软渲发布包（Run `50621755084` / Release `m3-stage2-50621755084`）全绿产出；4. ✅ 真机 LUN 0 分区（128 GiB `userdata` + 322.93 GiB `unixnu`）并刷入 16.39 GiB `SHNGROOT v2` 根镜像，2026-12-20 真机首次经 UFS 4.1 + VerifiedRoot 跑进 **macOS 27.3 用户态 `launchd`（PID 252+）**；5. ⏳ 已刷入 `data-reset=1` 首次初始化 128 GiB Data 持久层镜像（`tb323fu-macos27-m3-init-boot_a.img`），待核验桌面渲染与跨重启持久化 |
| **M4** | 核心外设与 GPU 硬件加速 | ⬜ 待开始 | 1. 移植 `pudding` 的 Adreno 840v2 Metal + DPU v13.0 零拷贝 120Hz；2. 适配 NT36536 触控/压感笔；3. 适配 WCN7860 Wi-Fi/蓝牙 |
| **M5** | 日用完善与多系统共存 | ⬜ 待开始 | 1. 音频（AW882xx + ADSP）、电池/充电、USB-C 外设/DP、深度睡眠；2. Stage 0 无损多系统切换（Android / Linux / macOS） |

## 详细契约

- M0 只读提取记录：[docs/M0-READONLY-EXTRACTION.md](M0-READONLY-EXTRACTION.md)
- M2 工程架构与并行开发契约：[docs/M2-CONTRACT.md](M2-CONTRACT.md)
- M3 工程契约（UFS/VerifiedRoot + macOS 27.3 Services + GOP/SoftMetal）：[docs/M3-CONTRACT.md](M3-CONTRACT.md)
