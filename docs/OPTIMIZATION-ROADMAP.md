# BALDUR (Y700 Gen 5 / SM8850P) macOS 27.3 代码审查与性能优化日程

> 基准提交：`c5589a7`（M4.5.1，CI Run `51106368435` 全绿）  
> 对标参考：同模具 Y700 Gen 4 社区移植（2026-12-23：`47.8s` 冷启 / `84 FPS` 4.15ms 拷贝 / 85°C 温控 / 双口 UCSI / VPU）、OnePlus Pad 2 Pro `v0.14.1`（2026-12-22）、Xiaomi 17 SM8850P（DPU v13.0 零拷贝 / A840v2）、Xiaomi Pad 6 Max（2026-12-23 `NativeMetal 7b8620c`）、`UniXNU/UniXNU` 上游（2026-12-23）。

---

## 一、为什么壁纸后加载、体感偏慢？（实机日志 + 源码实锤的 7 大瓶颈）

1. **GPU 显存池 512 MiB OOM 导致 `loginwindow` / `WindowServer` / `WallpaperAerialsExtension` 崩了重启（直接导致壁纸后出！）**
   - 2026-12-22 实机抓拍日志铁证：
     - `[BALDUR-A840-UC] client 3 method 2 -> 0xe00002bd`（`kIOReturnNoMemory`）连续刷屏
     - `[BALDUR-A840-TXT] loginwindow: problem texture (fmt 65 ... ERROR_OUT_OF_DEVICE_MEMORY)`
     - 随后 `WindowServer` / `loginwindow` / `WallpaperAerialsExtension` / `Dock` 整批被拉起重建，视觉上就是「桌面先出来，壁纸隔几秒才后加载出来」。
   - 根因：打包时传了 `baldur-a840-pool-mb=512`（而源码 `BaldurA840Core.c:2090` 默认支持到 `1024 MiB`，且设备本身是 **16 GB 内存**，当前 ADT `owned_memory_size` 也只开了 `8 GiB`）。

2. **强制 `tu-debug=sysmem` + `tu-cb=0` 废掉了 Adreno 840v2 的 64 MiB 片上 GMEM 分块渲染**
   - `board.toml:145-146` 硬编码了 `tu-debug=sysmem` 和 `tu-cb=0`，强迫 Turnip 绕过 Adreno 840v2 极其宽裕的片上 GMEM，把每个 RenderPass 都直接打到主存 DDR，带宽占用和渲染延迟暴增（尤其毛玻璃、阴影、高分壁纸合成）。

3. **每次 GPU 提交都在全量刷缓存，且 GPU 硬件中断未接线**
   - `BaldurA840Core.c:2972-2986`：`baldur-a840-flushall=1` + `baldur-a840-pool-clean=1` 默认全开。每次 `baldur_a840_submit()` 都会遍历该客户端最多 4096 个 BO，把**所有 imported BO 的每一个 4K 页**用 `flush_dcache64` 刷一遍（每帧可白刷几十 MB）；同时 `BaldurA840Accel.cpp:79` 硬编码 `NativeAdrenoCoherentImports=0`。
   - `BaldurA840Core.c:2601` 写了 `baldur_a840_irq_attach()`，但全仓无任何调用方，`gpu_irq_on` 永远为 `false`，导致每次 `baldur_a840_wait()` 都走 `delay(100)` 忙等 + `gpu_sleep(1)` 轮询，增加延迟和 CPU 发热。

4. **调试态 `vc-text=1` 同步滚动 23.15 MiB Write-Combine 显存拖慢冷启数倍**
   - Y700 Gen 4 社区 2026-12-23 实测 A/B 证明：去掉文本控制台滚屏（改 quiet graphics boot）后，冷启到 Dock 从 **`356s` 暴降到 `47.8s`（提速 7.4×）**。
   - 我们目前 `r1–r8` 打包都带了 `vc-text=1`，再加上 `xpcproxy`/`watchdogd` 刷屏，每滚一行都要搬动未缓存 WC 显存，极大拖慢 `WindowServer` 和 `WallpaperAgent` 启动。

5. **显示扫描输出仍为单核 CPU 拷贝（~23.15 MiB/帧），尚未启用多核拷帧或 DPU v13.0 零拷贝**
   - `BaldurGopDisplay` 每次 `WindowServer` 换帧都要在单线程里把 `1904×3040×4 = 23.15 MiB`（开启 `baldur-rotate=90` 还要 16×16 转置）拷到 WC 帧缓冲，且每帧先全量 `flush_dcache64` 整个 IOSurface。
   - 对比：Y700 Gen 4 用多线程零分配分带拷贝 + 去掉逐帧 WC 读回，单帧拷贝压到 **3.85–4.31 ms（峰值 84 FPS）**；同 SoC 的 SM8850P（Xiaomi 17）已跑通 **DPU v13.0（`0x09800000`）零拷贝硬件翻页 + 120 Hz**。

6. **UFS 存储与后台守护进程开销**
   - `board.toml` `kern.maxvnodes=65536`（上游 macOS 27.3 已调至 `32768` 省出 110–180 MiB wired 内存）；未禁用 Spotlight 索引（`UniXNU` 2026-12-21 `f56bff4` 已默认关闭，避免开机后台 `mds_stores` 抢占 UFS 带宽，拖慢壁纸与系统资源加载）。
   - `BaldurUfs` 虽已支持 IRQ+短自旋，需配合 `armcpu-idle-latency-us` 校准（`ArmCpu.cpp:630` 当前默认 `0`，导致 `IODelay(2)` 退化成定时器睡眠而非短自旋）。

7. **8.8 英寸小机身温控与功耗红线（稳定性隐患）**
   - 当前无 TSENS 主动温控降频驱动；Y700 Gen 4 同款 8.8 寸机身实测若无 `~85°C` 主动限频，连续负载/温启动会直接触发高通硬件过热复位（无 panic 日志）。

---

## 二、后续优化与功能排期（Roadmap）

### P0 — 零重编立即可验（就在今天 / 下一刷验证 Run `51106368435`）
- [ ] **验证 M4.5.1（Run `51106368435`）**：90° 横屏 + NT36536 触屏 + DWC3 xHCI USB Host + USB CDC + `BALDUR M45-DIAG`。
- [ ] **立即可调 boot-args 提速组合**（仅重打包 5 秒，不编内核）：
  - 显存池提至 `baldur-a840-pool-mb=1024`（先彻底消灭 `loginwindow` `ERROR_OUT_OF_DEVICE_MEMORY` 和壁纸重载！）；
  - 去掉 `vc-text=1`（日常 GUI 镜像走静默图形启动，大幅压缩冷启时间）；
  - 对比实测去掉 `tu-debug=sysmem`（启用 GMEM 分块渲染）与 `baldur-a840-flushall=0` / `baldur-a840-pool-clean=0`（依赖已探通的硬件 IO-Coherence）；
  - 评估 `armcpu-idle-latency-us=50`（修复 `IODelay` 误阻塞，提升 UFS 小块读速）与 `kern.maxvnodes=32768`。

### P1 — 短期高收益性能优化（M5 性能与流畅度冲刺）
- [ ] **A840v2 硬件中断接线**：将 SM8850P KGSL/RBBM GIC IRQ 接到 `baldur_a840_irq_attach()`，告别 `baldur_a840_wait()` 轮询，显著降低帧延迟与空载功耗。
- [ ] **扩大可用物理内存窗口**：将 `board.toml` `owned_memory_size` 从 `8 GiB (0x200000000)` 扩至 `12 GiB`（实机 16 GB RAM），为 1–2 GiB GPU 池 + macOS 文件缓存腾出充裕空间。
- [ ] **GPU 显存池扩容与动态分配优化**：提高 `GPU_MAX_BOS`（4096 → 8192）与 pool 上限（1024 → 1536/2048 MiB），并排查 `AGXAccelerator` `NativeAdrenoCoherentImports=1`（验证导入 IOSurface 的硬件一致性以彻底省去逐页 `flush_dcache64`）。
- [ ] **显示管线提速（两阶段）**：
  - 阶段 A（快赢）：参考同尺寸 8.8" 优化，给 `BaldurGopDisplay` 加上预分配零 `IOMalloc` 的**多线程分带 16×16 旋转拷贝**，目标单帧拷贝 `< 5 ms`、稳定 60–84 FPS；
  - 阶段 B（终极）：移植 SM8850P **DPU v13.0（`0x09800000`）零拷贝硬件翻页 + 120 Hz VSYNC**（可复用 `upstream/UniXNU-pudding/scripts/pudding_dpu.c` 框架适配 TB323FU 双 DSI 面板）。
- [ ] **关闭默认 Spotlight 索引 + 同步上游最新 `UniXNU` / `NativeMetal 7b8620c`**：同步上游 `f56bff4`（禁 Spotlight 省磁盘/CPU）与新版 `NativeMetal`（含 Turnip A8xx / FramePacing 改进）。

### P2 — 完整平板体验补齐（M6 硬件生态）
- [ ] **8.8" 主动温控与 CPU/GPU 频率策略（安全红线）**：移植 SM8850P TSENS 温控读取，设定 8.8 寸安全被动限频阈值（CPU/GPU `85°C`），避免长时间高负载过热硬重启。
- [ ] **背光调光 + 息屏唤醒（1–2 ms 快醒）**：适配 TB323FU 背光控制，并参考 Y700 Gen 4 实现触控 SRAM 存活检测（唤醒免重传 254 KB 固件，秒醒）与锁屏/息屏电源键唤醒。
- [ ] **WCN7860 Wi-Fi 6/7 & 蓝牙**：对齐 `UniXNU/Ath12kWifi`（PR #23/#26）与 `tb323fu-linux` 设备树/固件。
- [ ] **电池电量 / 充电遥测 + 双口 UCSI 协同**：只读 ADSP 电池电量与双口状态监控（短边快充 + 长边拓展坞/外设共存）。
- [ ] **音频 & 视频硬解（Iris VPU） & 屏幕软键盘**：后续跟进 `NativeIOA2Audio`、Iris VPU 硬件视频编解码，以及内核虚拟 HID 软键盘。
