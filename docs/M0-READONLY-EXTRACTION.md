# M0 真机只读备份与 `xbl_a` 提取操作手册

> **本阶段零风险原则**：全程仅做**只读备份与提取**，**不往平板写入任何字节、不解锁 BL、不擦除数据**。
> 适用机型：你的 **国行 Y700 5代（`TB323FU_PRC`，16 GB / 512 GB，`ZUXOS 2.0.12.088_ST_260610`）**。

---

## 第一步：前置防呆检查

1. **禁止系统 OTA 更新**（避免新版封堵 GBL 入口或改动内存布局）。
2. 平板电量保持 **50% 以上**，使用稳定 USB-C 数据线（台式机插主板后置 USB 口）。
3. 在电脑预留约 **30–60 GB** 磁盘空间存放全盘备份（建议另外再拷一份到移动硬盘或 NAS）。

---

## 第二步：在 Windows 安装 LTBox 与高通 9008 驱动

1. 打开浏览器访问 [miner7222/LTBox Releases](https://github.com/miner7222/LTBox/releases/latest)，下载最新的 Windows 压缩包（`ltbox-*-windows-x86_64.zip`）。
2. 解压到**纯英文、无空格的路径**，例如：`C:\Tools\LTBox\`。
3. 运行 `C:\Tools\LTBox\ltbox.exe`：
   - 首次启动若提示安装 **Qualcomm USB Driver（高通 9008 驱动）**，点击安装并**重启 Windows**。
   - （可选）如果电脑装有 Lenovo Software Fix，请先彻底退出，避免抢占端口。
4. 在 LTBox 界面下载对应 **TB323FU 国行（PRC）** 的官方固件包（我们需要里面配套的高通 EDL Firehose loader `.elf`/`.melf` 才能在 9008 下读取分区）。

---

## 第三步：进入 EDL 9008 模式（不拆机）

两种方式任选其一：

- **方式 A（最省事，通过当前已连上的 ADB）**：
  在 Windows 终端执行：
  ```powershell
  C:\platform-tools\adb.exe reboot edl
  ```
- **方式 B（纯按键，随时可用）**：
  平板完全关机 → 按住 **音量上键（Volume Up）** 不放 → 插入 USB-C 数据线 → 继续按住约 10 秒，直到黑屏且 Windows 设备管理器端口出现 **`Qualcomm HS-USB QDLoader 9008`**。

> 提示：如果 LTBox 扫描 9008 时报 `Sahara HELLO timed out`，在 `LTBox → Settings → Qualcomm USB driver` 切换为 **Userspace** 重试。

---

## 第四步：纯只读备份与核心分区提取

> ⚠️ **严禁点击 Flash / Write / Erase / Root**！本阶段只做 **Backup / Read**。

1. **全量关键分区备份（保底救砖网）**：
   - 在 LTBox 中执行 **EDL Backup**（或 `Advanced → EDL Operations → Read/Backup`），将备份保存到如 `D:\y700g5-backup-20261220\`。
   - **务必包含**：GPT 分区表（所有 LUN 的前 6 扇区）、`persist`、`modemst1`、`modemst2`、`fsg`、`xbl_a`、`xbl_config_a`、`abl_a`、`boot_a`、`init_boot_a`、`vendor_boot_a`、`efisp`、`vbmeta_a`。
2. **拷贝 M1 所需的 5 个镜像到本项目 `dumps/` 目录**（此目录已写入 `.gitignore`，绝不会上传）：
   从刚才的备份里把以下文件复制到 `dumps/` 目录（不要提交到 git）：
   - `xbl_a.img`（核心！解包拿 `uefiplat.cfg` 和全部高通 DXE 二进制）
   - `xbl_config_a.img`
   - `abl_a.img`（用于分析国行 `2.0.12.088` ABL 与 GBL 入口）
   - `boot_a.img`（核对 v4 boot header、内核加载偏移和 AVB 尾部）
   - `init_boot_a.img`（留作对比参考）

---

## 第五步：安全退出 9008 回到原厂 Android

- 在 LTBox 中点击 **`Reboot Device → System`**（需要 loader），平板会干净重启回原厂 Android，一切数据原封不动。

---

## 拿到 `xbl_a.img` 后我们会立刻做什么？

1. 在本地解包 `xbl_a.img`（UEFI Firmware Volume），提取：
   - 联想原厂 **`uefiplat.cfg`** → 自动比对 `device/memory-map-baseline.txt` 并生成 `Platforms/Lenovo/baldurPkg/Library/MemoryMapLib/MemoryMapLib.c` 和 `ConfigurationMapLib.c`；
   - 原厂高通 DXE 二进制（`Binaries/baldur/QcomPkg/Drivers/`）与 `APRIORI.inc` / `DXE.inc` / `RAW.inc`；
2. 基于 `upstream/Mu-Silicium` 的 `KaanapaliPkg` + `infinitiPkg` 模板，生成 **`baldurPkg`（Phase 1 最小化 UEFI + `UniXNU.efi`）**；
3. 跑通第一次编译（本地 Docker / GitHub Actions），生成 `SILICIUM_UEFI.fd` 与 `boot-phase1.img`——**在真机刷入第一行代码之前，先把固件静态校验全部跑绿**！
