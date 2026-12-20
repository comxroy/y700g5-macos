# M2 工程架构与并行开发契约 (`y700g5-macos` / `TB323FU` / `baldur`)

> **状态**：M0（9008 原厂全备份）与 M1（纯开源 EDK2 + `UniXNU Phase 1` 真机点亮 `1904×3040`）已于 2026-12-20 全部实机验收通过。本文档是 **M2（Phase 2 UEFI 嵌入式 Payload + 纯开源实体按键 + SM8850P macOS 27.3 4 KiB XNU 早期启动与 GitHub Actions `macos-26` 构建流水线）** 的唯一权威技术契约。

---

## 1. 已实机验证的硬件事实基线（所有模块必须严格遵守）

| 项目 | 实测确认值 | 来源 |
|---|---|---|
| 机型 / 代号 / 区域 | Lenovo Legion Tab Y700 Gen 5 / `TB323FU` / `baldur` / PRC (`ZAH20046CN`) | ADB + GPT + `xbl_config_a` |
| SoC / 架构 | Qualcomm Snapdragon 8 Elite Gen 5 (`SM8850P` / `kaanapali` / `canoe`), 8× Oryon (6E + 2P), Gunyah EL2 → OS 运行于 EL1 | ADB + `device/memory-map-baseline.txt` |
| CPU MPIDR 拓扑 | E-cluster: `0x0, 0x100, 0x200, 0x300, 0x400, 0x500`; P-cluster: `0x10000, 0x10100`; PSCI `smc`; `timebase-frequency = 19200000` (19.2 MHz) | `upstream/UniXNU-pudding` + `upstream/tb323fu-linux` |
| GICv3 | Distributor `0x17000000` (`0x10000`), Redistributors `0x17080000` (`0x200000`, stride `0x40000`), SGI 1 (`0x800ffff`) | `KaanapaliPkg.dsc.inc` + `UniXNU-pudding` |
| 高端连续 13 GiB DDR | `0x8c0000000 .. 0xc00000000` (`0x340000000` = 13 GiB，无空洞)；DarwinBoot `owned_memory_size = 0x200000000` (8 GiB) | `device/memory-map-baseline.txt` |
| UEFI FD 地址与大小 | `FD_BASE = 0xC6900000`, `FD_SIZE = 0x300000` (3 MiB), `UEFI_Stack = 0xC6E0D000` (`0x40000`), `DXE_Heap = 0xB00F0000` (`0x131A0000`) | `stock 2.0.12.088 xbl_config_a` + M1 真机点亮 |
| 显示帧缓冲 | `0xFC800000`, `0x2B00000` (43 MiB), `1904×3040`, stride `7616` (`1904 * 4`), `a8r8g8b8`, **必须映射为 Write-Combine (`UNCACHED_UNBUFFERED_XN` / `VM_WIMG_WCOMB`)** | M1 真机点亮 + `tb323fu-linux` |
| 实体按键 | **Volume Up**: `TLMM GPIO 101` (`0x0F100000 + 101*0x1000 + 0x04`, active low); **Volume Down / Power**: `PMK8850 PON` (`pon_resin` / `pon_pwrkey`, SPMI `0x0C426000`) | `tb323fu-linux` `baldur-keys.dtsi` + `UniXNU-pudding` |
| 关键存储/总线基址 | `TLMM = 0x0F100000` (`0x1000000`), `APPS_SMMU = 0x15000000` (`0x200000`), `DWC3 USB = 0x0A600000` (`0xE000`), `UFS HC = 0x01D84000`, `UFS PHY = 0x01D80000`, `UFS SMMU SID = 0x60` | `xbl_config_a` + `tb323fu-linux`（DS-2 须逐项与 `0054-*.patch` 核实精确 IRQ/reg） |
| 启动镜像格式 (`boot_a`) | Android Boot Header v4, `pagesize = 4096`, **`ramdisk_size = 0`**, 固定 96 MiB (`100,663,296` B), 必须保留原厂 `2.0.12.088` GKI boot signature + `vbmeta` + `AVBf` 尾部（通过 `upstream/tb323fu-linux/tools/boot-repack-kernel.py` 封装）；BootShim 头部须为 `text_offset=0, flags=0xa, magic="ARM\x64"` | M1 真机点亮实证 |
| UEFI 黄金原则 | **零高通闭源 DXE**（严禁引入未打补丁的 `ClockDxe` / `PmicDxeLa` / `HALIOMMUDxe` / `ArmSmmuDetach`，否则会切断视频模式 LCD 的 MDSS/DSI 扫描时钟导致白屏） | M1 真机二分排障实证 |
| 目标 macOS Profile | `macos-27.3-26C5035r` (`Mac17,11` / `T6050`, 4 KiB arm64e XNU `12377.121.6`) | `upstream/UniXNU/profiles/os/macos-27.3-26C5035r` |

---

## 2. 跨模块接口契约（所有子任务必须对齐）

### 2.1 BootShim ↔ BaldurSec ↔ BaldurPayloadDxe（Phase 2 嵌入式 Payload 契约）
- **`boot_a` 布局**（`ramdisk_size = 0`，96 MiB 上限）：
  `[BootShim.bin] + [SILICIUM_UEFI.fd (0x300000)] + [4 KiB 对齐的 FAT32 或 UNXNFAT1 Payload]`
- **`BootShim.S`**：
  - 未定义 `EMBEDDED_PAYLOAD_SIZE`（Phase 1）：`image_size = FD_SIZE + (_Payload - _Head)`，进入 `FD_BASE` 时 `x0 = ABL FDT`, `x2 = 0`, `x3 = 0`。
  - 定义 `EMBEDDED_PAYLOAD_SIZE`（Phase 2）：`image_size = FD_SIZE + EMBEDDED_PAYLOAD_SIZE + (_Payload - _Head)`，仅拷贝 `FD_SIZE` 到 `FD_BASE`，Payload 原地保留在 RAM，进入 `FD_BASE` 时传入：
    - `x0` = ABL 原始实时 FDT 地址
    - `x2` = `x1 + FD_SIZE`（Payload 物理基址）
    - `x3` = `EMBEDDED_PAYLOAD_SIZE`（Payload 字节数）
- **`BaldurSec`**：
  - `ModuleEntryPoint.S` 将 `(x0, x2, x3)` 存入 `x19, x20, x21`，调用 `SecEntry(EntryFdt, PayloadBase, PayloadSize)`。
  - 始终发布 `mEntryArgHobGuid` (`{0xDAEE82E6, 0x8090, 0x4E72, {0xBF, 0xB9, 0x78, 0xC1, 0x3C, 0xD4, 0xE3, 0x59}}`) 供 `DarwinBoot` 与 `UniXNURamDiskDxe` 使用。
  - 当 `PayloadSize != 0` 时发布 `mBaldurPayloadHobGuid` (`{0x5E1D9C3A, 0x7B24, 0x4F0E, {0x9A, 0x6D, 0x2C, 0x8F, 0x1B, 0x4E, 0x7D, 0x10}}`)，结构体为：
    ```c
    typedef struct {
      UINT64 Base;
      UINT64 Size;
      UINT64 EntryFdt;
    } BALDUR_PAYLOAD_INFO;
    ```
- **`BaldurPayloadDxe`**：读取 `mBaldurPayloadHobGuid`，支持原始 FAT32 与 `UNXNFAT1` 分块压缩镜像，注册为只读 `EFI_BLOCK_IO_PROTOCOL`（`MEDIA_RAM_DISK_DP`），使 `FatDxe` 自动挂载 `\EFI\UniXNU\unixnu.toml`、`kernel.macho.lzma`、`baldur.dtb` 等。

### 2.2 `board.toml` ↔ `configs/baldur_macos_defconfig` ↔ `package/Baldur*` 归档与符号契约
M2 阶段 `baldur_macos_defconfig` 与 `board.toml` 对齐以下 3 个设备静态库（全部在 `package/` 下，由 `scripts/build-baldur-*.py` 构建）：
1. `build-baldur-armcpu.py` → `{tree}/build/baldur-armcpu/libBaldurArmCpu.a`（SM8850P 8 核 Oryon SMP、GICv3 `0x17080000`、SGI 1、PoC `dc civac` + PSCI `CPU_ON`）
2. `build-baldur-early-console.py` → `{tree}/build/baldur-early-console/libBaldurEarlyConsole.a`（Write-Combine `0xFC800000` `1904×3040` GOP 帧缓冲终端与早期进度条/Panic 屏显，导出 `baldur_early_console_init()` / `baldur_early_console_putc(int c)`）
3. `build-baldur-usb-cdc.py` → `{tree}/build/baldur-usb-cdc/libBaldurUsbCdc.a`（SM8850P DWC3 `0x0A600000` 早期 USB CDC-ACM 串口日志，导出 `baldur_usb_cdc_init()` / `baldur_usb_cdc_putc(int c)`）

对应编译宏（定义于 `configs/baldur_macos_defconfig` 的 `CONFIG_XNU_EXTRA_CFLAGS`）：
- `-DXNU_BALDUR_EARLY_CONSOLE=1`
- `-DXNU_BALDUR_USB_CDC=1`

### 2.3 Clean-Room 与 Git 安全红线（所有子任务硬约束）
- 绝不向仓库提交任何闭源固件、Apple 二进制/IPSW/kernelcache、高通 `.elf/.efi/.mbn`、设备序列号或私钥。
- `.github/workflows/macos-kernel.yml` 必须遵循 `tb322fc-unixnu-macos` 的 clean-room 上传策略：默认仅上传开源 `.a` 归档和 `prelink-report.json`，仅当配置了 `vars.UNIXNU_ARTIFACT_RECIPIENT` (`age1...`) 时才用 `age` 加密上传 `kernel.macho.lzma.age`。
- 严禁修改 `dumps/`、`upstream/`、`scripts/win-edl-*.py`（由 Lead 独占管理）。

---

## 3. 并行子任务划分（写范围严格互斥）

| 子任务 | 独占写范围 | 禁止触碰 | 验收命令 |
|---|---|---|---|
| **DS-1** (`m2-uefi-phase2-buttons`) | `firmware/BootShim/BootShim.S`, `firmware/Platforms/Lenovo/baldurPkg/**`, `scripts/build-uefi.sh`, `scripts/pack-phase1-boot.py`, `scripts/pack-phase2-boot.py` | `board.toml`, `soc/`, `dts/`, `configs/`, `patches/`, `package/`, `.github/` | Docker 编译 Phase 1 & Phase 2 (`RELEASE`) 零报错 + `pack-phase1-boot.py` & `pack-phase2-boot.py --self-test` 全绿 |
| **DS-2** (`m2-board-soc-dts`) | `board.toml`, `feeds.toml`, `hardware.toml`, `upstream.lock.json`, `soc/sm8850/**`, `dts/baldur.dts`, `configs/baldur_macos_defconfig`, `patches/xnu/**` | `firmware/`, `package/`, `tools/`, `.github/`, `scripts/` | Docker `dtc` 编译 `dts/baldur.dts` 零报错 + TOML/JSON 解析通过 + 零 SM8750 (`0x16000000`) 残留 |
| **DS-3** (`m2-kernel-packages-ci`) | `package/BaldurArmCpu/**`, `package/BaldurEarlyConsole/**`, `package/BaldurUsbCdc/**`, `scripts/build-baldur-*.py`, `tools/ci_*.py`, `tools/baldur_bootargs.py`, `.github/workflows/**` | `firmware/`, `board.toml`, `soc/`, `dts/`, `configs/`, `patches/` | `python3 -m py_compile` 全绿 + `tools/ci_audit.py` clean-room 检查通过 + YAML 语法校验通过 |
