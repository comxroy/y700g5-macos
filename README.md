# Y700 5代（TB323FU / baldur）原生 macOS 移植项目

> 目标：将原生 macOS 27.3（arm64e，4 KiB 页 XNU，非虚拟机）移植到 **联想拯救者 Y700 5代（TB323FU，第五代骁龙 8 至尊版 SM8850P / Adreno 840）**。

## 实机硬件与固件基线（2026-12-20 只读核验）

| 项目 | 实测值 |
| :--- | :--- |
| 机型 / 区域 | `TB323FU`（国行 `TB323FU_PRC`，板级代号 `baldur`） |
| 固件版本 | `TB323FU_CN_OPEN_USER_Q00020.0_A16_ZUXOS_2.0.12.088_ST_260610`（Android 16，安全补丁 `2026-06-05`） |
| 内核版本 | `6.12.30-android16-5`（aarch64, 4k） |
| SoC / 虚拟化 | Qualcomm `SM8850P`（`canoe` / `kaanapali`），EL2 常驻 `gunyah` |
| 内存 / 存储 | 16 GB RAM（15,606,732 kB）/ 512 GB UFS |
| 屏幕 | `1904 × 3040`（CSOT 双 DSI LCD，`splash_region = 0xfc800000`, `0x2b00000`） |
| 当前状态 | `locked` / `green` / 槽位 `_a` / 未 Root |

> **安全红线**：
> 1. **禁止系统 OTA 升级**：当前 `ZUXOS 2.0.12.088` 已知保留 GBL 入口且内存映射与基线完全一致。
> 2. **先备份再动分区**：任何写入前必须完成 EDL 9008 全量备份并异地留存。
> 3. **禁止提交闭源/敏感文件**：`dumps/`、`upstream/`、原厂固件、Apple 系统文件、设备 CPUID/序列号均在 `.gitignore` 中屏蔽。
> 4. **严禁手刷上游 `gbl_root_canoe`**：锁 BL 状态下务必仅使用 LTBox 匹配国行（PRC）的 `gbl_root_baldur`，切勿修改 `recovery`/`vbmeta`/`dtbo`/`vendor_boot`/`super`。

## 目录结构

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — 四合一嫁接技术架构与组件来源映射
- [docs/ROADMAP.md](docs/ROADMAP.md) — M0–M5 分阶段里程碑与验收门禁
- [docs/M0-READONLY-EXTRACTION.md](docs/M0-READONLY-EXTRACTION.md) — M0 真机只读备份与 `xbl_a` 提取手册
- `device/` — 实机只读基线参数与内存映射参考
- `scripts/probe-device.sh` — 只读 ADB 设备自检脚本
- `upstream/` — 本地浅克隆的上游参考仓库（忽略不入库）
- `dumps/` — 本地存放从真机提取的镜像（忽略不入库）

## 当前阶段

- **当前里程碑**：`M0`（准备只读 9008 备份与 `xbl_a.img` 提取，同时完成本地工程脚手架与上游基线拉取）
- 详见 [docs/ROADMAP.md](docs/ROADMAP.md)。
