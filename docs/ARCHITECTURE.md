# 技术架构：Y700 5代（TB323FU / baldur）四合一嫁接路线

本项目并非从零编写全套固件和内核，而是将四个高度对口的开源基线按层次组合，补齐 `baldur` 板级适配层：

```text
[原厂引导层]  XBL → ABL（锁 BL + LTBox/gbl_root_baldur 内存补丁放行 boot_a）
                   └─▶ Gunyah Hypervisor 常驻 EL2
[BootShim]    Mu-Silicium BootShim（Android v4 boot.img 壳，FD base 0xC6900000）
[板级 UEFI]   Mu-Silicium KaanapaliPkg（SM8850）+ baldurPkg（源自 Y700 5代 xbl_a 解包 DXE）
                   ├─▶ SimpleFbDxe（继承 0xfc800000 GOP 帧缓冲，1904×3040）
                   ├─▶ ButtonsDxe（音量键）+ UniXNURamDiskDxe + DiskIoDxe + FatDxe
                   └─▶ UniXNU.efi 启动菜单 → DarwinBoot.efi
[内核层]      UniXNU 4 KiB 页 arm64e XNU（EL1，macOS 27.3 profile）
                   ├─▶ CPU / GICv3 / TLMM / SCMI-over-PDP / TSENS  ← 移植自 UniXNU-pudding (SM8850)
                   ├─▶ Adreno 840v2 GPU + SM8850 DPU v13.0         ← 移植自 UniXNU-pudding (SM8850)
                   ├─▶ NT36536 触控/压感笔 + WCN7860 Wi-Fi/BT      ← 复用 onepluspad-2pro-macos (同型号外设)
                   └─▶ 双 DSI 背光 / AW882xx 音频 / 电源 / USB-C   ← 参照 tb323fu-linux 设备树与驱动
[用户态层]    macOS 27.3（26C62）恢复镜像 + APFS 系统盘 + 信任缓存 + Turnip/Metal 用户态
                   ← 参照 onepluspad-2pro-macos 与 tb322fc-unixnu-macos（GitHub Actions macos-26 云端构建）
```

## 四大上游参照分工

| 上游仓库 | 角色 | 本项目复用内容 |
| :--- | :--- | :--- |
| `Project-Silicium/Mu-Silicium` | SM8850 UEFI 底座 | `Silicon/Qualcomm/KaanapaliPkg`、`Platforms/OnePlus/infinitiPkg` 模板、`SimpleFbDxe` |
| `UniXNU/UniXNU` | 引导与 XNU 框架 | `UniXNU.efi`、`DarwinBoot`、`UniXNURamDiskDxe`、`macos-27.3` profile 与构建 CLI |
| `daisukiKaffuChino/UniXNU-pudding` | SM8850 芯片驱动参照 | SM8850 8 核 Oryon SMP、SCMI-over-PDP、GICv3 SGI 1、TLMM `0x0f100000`、Adreno 840v2、DPU v13.0、WCN7860 |
| `yzddmr6/onepluspad-2pro-macos` | macOS 27.3 完整桌面栈 | APFS 系统盘组装、信任缓存生成、Metal/Turnip、NT36536 触控/笔、WCN7860 CoreWLAN/BT、VideoToolbox Iris |
| `joonhoekim/tb323fu-linux` | `baldur` 板级硬件真相 | 完整设备树、外设供电/时钟/GPIO、内存映射基线（已核实 `2.0.12.088` 与 `18.0.12.104` 一致）、9008 恢复流程 |
| `5aaee9/tb322fc-unixnu-macos` | 云端 CI 与安全 bring-up 模板 | GitHub Actions `macos-26` 编译 XNU/UEFI、分阶段 Phase 1/2 bring-up、GOP 文本台 + DWC3 USB 串口日志 |

## 骨头一（M1）核心策略：最小化 UEFI 先点亮

为了把早期黑屏排错面缩到最小，M1 阶段的 `baldurPkg` 采用**双阶段策略**：
1. **Phase 1（最小化菜单点亮）**：
   - 设 `USE_CUSTOM_DISPLAY_DRIVER = 0`（走通用 `SimpleFbDxe`，直接复用 `0xfc800000` 开机帧缓冲）；
   - **暂不加载 `UFSDxe`**（参考 Y700 4代 `tb322fc-unixnu-macos`），仅依赖 `UniXNURamDiskDxe` + `DiskIoDxe` + `Fat` 读取打包在 `boot.img` 内的 FAT 载荷；
   - 目标：屏幕稳定亮起 `UniXNU` 菜单，响应音量键选择，可正常重启回 Android / fastboot。
2. **Phase 2（接入 DarwinBoot 与 UFS/Payload）**：
   - 在 Phase 1 稳定后，逐步放开 `DarwinBoot` 载荷加载，随后按需接入 `UFSDxe` 或由 XNU 内核原生 UFS 驱动接管存储。
