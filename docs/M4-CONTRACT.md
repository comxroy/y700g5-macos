# M4 Contract — Baldur (TB323FU / SM8850P) Adreno 840v2 Hardware Metal

> Single source of truth coordinating parallel workers **M4-DS1**, **M4-DS2**, and **M4-DS3** with strictly disjoint write scopes.

## 0. Hard Clean-Room & Security Invariants

1. **ZERO proprietary binaries or firmware blobs** in git or GitHub CI:
   - Never commit `.bin`, `.fw`, `.mbn`, `.elf`, `.img`, `.macho`, `.age`, or C byte-array dumps of `gen80200_*`.
   - At runtime, `BaldurA840` loads `firmware/gen80200_gmu.bin`, `firmware/gen80200_sqe.fw`, `firmware/gen80200_aqe.fw`, and `firmware/gen80200_zap.mbn` from `/chosen/memory-map/GpuAddon` (`NGPUADD2`) via `BaldurAddonFw`, pre-cached into RAM during `bsd_init` **before** `native_gpu_addon_release()` frees `GpuAddon`.
   - Local `scripts/pack-m3-stage2-boot.py --gpu-fw-dir <dir>` injects the 4 locally extracted `gen80200_*` files into `kernel.macho.gpuaddon` (`NGPUADD2`) on the user's machine when assembling `boot_a.img`.
2. **ZERO legacy SoC residue** in any `baldur` file (enforced by `tools/ci_audit.py`):
   - Forbidden tokens (case-insensitive): `tb`+`322fc`, `sm`+`8750`, `0x`+`16000000`, `0x`+`16080000`.
   - Never reference `UNIXNU_GPU_FW_AGE_KEY`, `mu_wide_platforms`, or `xiaomipad8pro`.
3. **Zero chained-fixup imports (`-fixup_chains`)**:
   - Every archive builder MUST call `coalesce_weak_for_fixup_chains()` from `scripts/baldur_archive_util.py` and `target.check_object()` on every `.o`.
   - Never modify `patches/xnu/core/*` unless strictly necessary (keep XNU object cache warm on CI).

---

## 1. Hardware Facts (TB323FU / SM8850P / Kaanapali — Adreno 840v2)

Verified bit-for-bit against `upstream/tb323fu-linux` (`memory-map-zui-18.0.12.104.txt`, `0003-arm64-dts-qcom-Add-GPU-support-for-Kaanapali.patch`) and `upstream/UniXNU-pudding`:

- **GPU**: Adreno 840v2 (`gen80200`), base `chip_id = 0x44050a01`, runtime 3-slice `chip_id = 0x44050a31`, `gmu_chipid = 0x08020100`.
- **GMEM / UBWC**: `18 MiB` GMEM @ `64 MiB` (`0x04000000`), `uche_trap_base = 0x1fffffffff000`, UBWC 6.0 (`highest_bank_bit = 16`, `ubwc_swizzle = 6`, `macrotile_mode = 1`, `ubwc_version = 6`).
- **MMIO & Reserved Regions**:
  - `gpu@0x03d00000` (`0x40000`), `gmu@0x03d37000` (`0x68000`), `gmu_ao@0x03d40000`, `rscc@0x03d50000`, `cx_dbgc@0x03d61000`, `gx_clkctl@0x03d68024`, `gpucc@0x03d90000` (`0x9800`), `cx_misc@0x03d9e000`
  - `kgsl-smmu@0x03da0000` (`0x40000`, 24 SMRs, 21 CBs, 36-bit IAS/OAS, SID 5 = GMU, SID 0 = `gfx3d_user`)
  - `aop_cmd_db_region@0x81c60000` (`0x20000`)
  - `gpu_microcode_region@0x9959a000` (`0x2000`, TZ PAS 13 ZAP window)
- **Firmware entries in `NGPUADD2`**:
  - `firmware/gen80200_gmu.bin`
  - `firmware/gen80200_sqe.fw`
  - `firmware/gen80200_aqe.fw`
  - `firmware/gen80200_zap.mbn`
- **Pinned Turnip / NativeAdreno ABI**:
  - Compiled directly against `.work/UniXNU/drivers/Adreno740/NativeAdrenoABI.h` (`NativeAdrenoAbiVersion = 2`, `NativeAdrenoAbiMaxBuffers = 128`, `NativeAdrenoAbiScopedMaxBuffers = 160`).
  - `NativeAdrenoMethodQuery`: returns `abi_version = NativeAdrenoAbiVersion`, `input_bits = baldur_a840_input_bits()` (36 when 36-bit SMMU active, else 32), `output_bits = 36`, `flags = NativeAdrenoParamsHostImport`, `max_bo_bytes = 256 MiB`.
  - `NativeAdrenoMethodSubmit`: accepts `NativeAdrenoAbiSubmit` (128 IBs), `NativeAdrenoAbiSubmitScoped` (160 entries with `NativeAdrenoSubmitScopedImports` in `reserved`), AND legacy 16-IB submit.
  - `NativeAdrenoMethodSetPriority` (17) & `NativeAdrenoMethodNote` (18): return `kIOReturnSuccess` cleanly (no-op).
  - `NativeAdrenoMethodGetDeviceInfo`: returns `chip_id = baldur_a840_chip_id()` (`0x44050a31`), 18 MiB GMEM, UBWC 6.0, client `va_start`/`va_size`, `flags = NativeAdrenoDeviceClientIova`.

---

## 2. Cross-Archive C Symbol Contract

### 2.1 `BaldurMacos27Services` (`BaldurAddonFw`) -> `BaldurA840`
Defined strongly in `package/BaldurMacos27Services/BaldurAddonFw.cpp`, declared in `package/BaldurMacos27Services/BaldurAddonFw.h`:
```c
// Existing (unchanged):
int baldur_addon_fw_load(const char *path, uint32_t expected_len,
                         const uint8_t expected_sha256[32],
                         uint8_t **out_data, uint32_t *out_len);

// New in M4:
// Inflates `path` from /chosen/memory-map/GpuAddon (NGPUADD2) without requiring
// a compile-time SHA-256 (for device-signed stock firmware injected at local pack time).
// Caller frees *out_data with IOFreeData(*out_data, *out_len).
int baldur_addon_fw_load_any(const char *path, uint8_t **out_data, uint32_t *out_len);

// Pre-caches the 4 Adreno 840v2 firmware blobs from NGPUADD2 into kernel memory.
// MUST be called synchronously in native_baldur_services_start() BEFORE
// native_owner_macos_data_prepare() invokes native_gpu_addon_release().
// Returns count of blobs cached (0..4).
unsigned baldur_addon_fw_precache_a840(void);

// Returns a borrowed pointer to a pre-cached blob (by basename e.g. "gen80200_gmu.bin"
// or full path "firmware/gen80200_gmu.bin"). Returns 0 on hit, -2 on miss.
int baldur_addon_fw_get_cached(const char *name, const uint8_t **out_data, uint32_t *out_len);
```

### 2.2 `BaldurA840` -> `BaldurMacos27Services`
Defined strongly in `package/BaldurA840/BaldurA840Start.cpp` / `BaldurA840Core.c`, declared `weak_import` in `Macos27Services.cpp`:
```c
// Called synchronously from native_baldur_services_start() (during bsd_init before launchd):
// - If boot-arg `baldur-a840` is 0 or absent: returns immediately.
// - Reserves the contiguous GPU buffer pool early (default 1024 MiB, override `baldur-a840-pool-mb`)
//   before launchd fragments RAM.
// - Spawns async bring-up thread running Levels 1..15, publishing "NativeAdrenoGpu", and when
//   baldur-a840 >= 2 registering deferred AGXAccelerator (MetalPluginName="NativeAdrenoMetal").
void native_baldur_a840_start(void);

// Diagnostics for BALDUR DIAG line in native_exit_trace():
int      baldur_a840_ready(void);          // 1 once Level 14+ GPU engine is live
int      baldur_a840_accel_ready(void);    // 1 once AGXAccelerator is registered
uint32_t baldur_a840_chip_id(void);        // 0x44050a31 once probed
uint32_t baldur_a840_issued(void);         // latest submitted fence seqno
uint32_t baldur_a840_retired(void);        // latest hardware retired fence seqno
uint32_t baldur_a840_prop_reads(void);     // AGXAccelerator MetalPlugin* reads
```

### 2.3 `BaldurA840` -> `BaldurGopDisplay` (Fence Synchronization)
In `package/BaldurGopDisplay/GopDisplaySupport.cpp`, mark these fallback stubs `__attribute__((weak))`:
- `native_adreno_fences(uint32_t *submitted, uint32_t *retired)`
- `native_adreno_fences_detail(uint32_t *a, uint32_t *b, uint32_t *c)`
- `native_adreno_surface_fence(uint64_t first_pa, uint64_t mid_pa, uint64_t last_pa, void *info)`
- `native_adreno_register_display_wake(void (*cb)(void *ctx), void *ctx)`
- `native_adreno_arm_display_watch(uint32_t r0Target, uint32_t r1Target, uint32_t globalTarget, bool useSurface)`
- `native_adreno_disarm_display_watch(void)`

In `package/BaldurA840/BaldurA840Core.c`, define **strong**:
- `bool native_adreno_fences(uint32_t *submitted, uint32_t *retired)`: when `baldur_a840_ready()`, stores `baldur_a840_issued()` and `baldur_a840_retired()` and returns `true`; otherwise returns `false`.
- `bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *ring_retired)`: when `baldur_a840_ready()`, stores `issued`, `retired`, `retired` and returns `true`; otherwise `false`.

---

## 3. Boot-Args & Archive Order

### 3.1 `board.toml` `[kernel].archives` (Exact 12-Entry M4 Order)
1. `"build-corecrypto-14.py"`
2. `"build-corecrypto-14.py --namespace"`
3. `"component:ArmDTPlatform"`
4. `"component:ArmCpu"`
5. `"build-baldur-armcpu.py"`
6. `"build-libpthread-kernel.py"`
7. `"build-baldur-early-console.py"`
8. `"build-baldur-usb-cdc.py"`
9. `"build-baldur-source-storage.py"`
10. `"build-baldur-macos27-services.py"`
11. `"build-baldur-a840.py"`
12. `"build-baldur-gop-display.py"`

### 3.2 `configs/baldur_macos_defconfig`
- Append `-Wl,-force_load,{tree}/build/baldur-a840/libBaldurA840.a` to `CONFIG_XNU_EXTRA_LD_ARCHIVES`.
- Append `-DXNU_BALDUR_A840=1` to `CONFIG_XNU_EXTRA_CFLAGS`.

### 3.3 `board.toml` `[payload].kernel_args` Additions (Total <= 1000 ASCII bytes)
Add:
- `"baldur-a840=2"` (0=off, 1=engine bringup+self-test only, 2=full Metal `AGXAccelerator`; when `baldur-a840 >= 2`, `Macos27Services` skips `NativeSoftGpu` unless `baldur-soft-gpu=2` forces it)
- `"tu-debug=sysmem"` (safe sysmem rendering mode for initial A840v2 bring-up)
- `"tu-cb=0"` (disable chained command-buffer edge cases during initial bring-up)

---

## 4. Disjoint Worker Scopes

| Worker | Owned Files (Write Scope) |
|---|---|
| **M4-DS1** | `package/BaldurA840/**`, `scripts/build-baldur-a840.py` |
| **M4-DS2** | `scripts/build-baldur-adreno-metal.py`, `package/BaldurMacos27Services/BaldurAddonFw.h`, `package/BaldurMacos27Services/BaldurAddonFw.cpp`, `package/BaldurMacos27Services/Macos27Services.cpp`, `package/BaldurGopDisplay/GopDisplaySupport.cpp` |
| **M4-DS3** | `board.toml`, `configs/baldur_macos_defconfig`, `tools/baldur_bootargs.py`, `tools/ci_m3_release.py`, `scripts/pack-m3-stage2-boot.py`, `.github/workflows/macos-kernel.yml`, `.github/workflows/macos-m3-release.yml`, `tools/ci_audit.py` |
