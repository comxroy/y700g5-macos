# BaldurArmCpu

`ArmCpu` driver for the Lenovo Legion Tab Y700 Gen 5 (`TB323FU` / `baldur`, Qualcomm
SM8850P / kaanapali, 8x Oryon). It brings up all eight CPUs, the GICv3, the
architectural timer and the PSCI CPU_ON path, so the macOS 27.3 XNU kernel can
run SMP on the tablet.

Built as `libBaldurArmCpu.a` by `scripts/build-baldur-armcpu.py` at
`{tree}/build/baldur-armcpu/libBaldurArmCpu.a`.  `XNU_ARMCPU=1` force-loads
`{tree}/build/armcpu/libArmCpu.a` (the `component:ArmCpu` product), so the
board build command — ordered after `component:ArmCpu` in
`board.toml [kernel].archives` — also installs the same archive there in
place.

## SM8850P specifics

| Item | Value |
| --- | --- |
| E-cluster MPIDR | `0x0, 0x100, 0x200, 0x300, 0x400, 0x500` (Aff2 = 0) |
| P-cluster MPIDR | `0x10000, 0x10100` (Aff2 = 1) |
| GICv3 Distributor | `0x17000000` (`0x10000`) |
| GICv3 Redistributors | `0x17080000` (`0x200000`, stride `0x40000`) |
| GICv3 ITS | `0x17040000` |
| Cross-CPU IPI | SGI 1 (`ICC_SGI1R_EL1` INTID field, bit 24) |
| Timer | `CNTFRQ_EL0 = 19200000` (19.2 MHz), PPI 27 |
| PSCI conduit | `smc` (Gunyah EL2) |

The source carries the SM8850 (pudding) ArmCpu 7620b651 fixes that were
verified on real SM8850 hardware and carry over to SM8850P:

* **MPIDR Aff2 mask `0xffffff`** — the Oryon prime cores only differ in Aff2
  (`0x10000` / `0x10100`); the old `0xffff` mask made them alias cpu0/cpu1.
* **`kSgiPpiEnable = 0x0800ffff`** — enables SGI 0..15 and the virtual timer
  PPI 27. SM8850P routes its cross-CPU IPI on SGI 1; the stock
  `1U | (1U << 27)` mask disabled it and left secondary cores stranded in WFI.
  `armcpu-sgi=0..15` can select another SGI for diagnostics.
* **`cleanToMemory()` (`dc civac` to PoC)** before `PSCI CPU_ON` — the new core
  starts with MMU and caches off, so the reset vector page, `ResetHandlerData`
  and `const_boot_args` are written back to the point of coherency first.
* **`armcpu-spi-ipi=1`** — software-pended SPIs 1008..1015 are the per-core
  IPIs on Gunyah (the `ICC_SGI1R_EL1` write is emulated by the hypervisor).
  `armcpu-self-ipi=1` makes every core send itself the start-up SGI from
  `initCPU`, as XNU's `processor_up()` expects.
* Boot-args: `armcpu-spi-ipi=1 armcpu-self-ipi=1 smp=1`, optional
  `armcpu-idle-latency-us=50`, `diag=1`, `armcpu-edge=1`.

## Files

* `ArmCpu.cpp` — the driver (adapted from `UniXNU-pudding` `scripts/vendor/ArmCpu/`).
* `ArmCpuSleep.h` — board sleep callback layout (`armcpu_sleep_register`).
* `tools/check-mmio-access.py` — host check that every device register access
  is a single load/store (Gunyah traps and emulates only those forms).

SPDX-License-Identifier: BSD-2-Clause-Patent (see `LICENSE`).
