#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR (TB323FU / SM8850P) Adreno 840v2 static archive (libBaldurA840.a).

Compiles vendor ArmSmmu4K* + BaldurA840Core.c against bsd/DEVELOPMENT/bsd_init.o.json
and BaldurA840Uc.cpp / deferred BaldurA840Accel.cpp / BaldurA840Start.cpp against
iokit/DEVELOPMENT/IOPlatformExpert.cpo.json, using pinned NativeAdrenoABI.h (ABI v2)
from framework/drivers/Adreno740 and runtime NGPUADD2 firmware loading via BaldurAddonFw.
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from baldur_archive_util import (
    build_compile_cmd,
    coalesce_weak_for_fixup_chains,
    defer_constructor,
    load_compile_record,
    load_helper,
    pack_archive_and_invalidate,
    resolve_context,
)


def main() -> None:
    device, tree, framework, _ = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    c_record = load_compile_record(tree, "bsd/DEVELOPMENT/bsd_init.o.json")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")

    adreno_dir = framework / "drivers/Adreno740"
    if not (adreno_dir / "NativeAdrenoABI.h").is_file():
        raise SystemExit(f"Missing pinned NativeAdrenoABI.h under {adreno_dir}")

    svc_dir = device / "package/BaldurMacos27Services"
    if not (svc_dir / "BaldurAddonFw.h").is_file():
        raise SystemExit(f"Missing BaldurAddonFw.h under {svc_dir}")

    src_dir = device / "package/BaldurA840"
    if not src_dir.is_dir():
        raise SystemExit(f"Missing BaldurA840 sources under {src_dir}")

    vendor_c = sorted((src_dir / "vendor").glob("ArmSmmu4K*.c"))
    if not vendor_c:
        raise SystemExit(f"Missing ArmSmmu4K*.c sources under {src_dir / 'vendor'}")

    output = tree / "build/baldur-a840"
    output.mkdir(parents=True, exist_ok=True)

    includes = [
        output,
        src_dir,
        src_dir / "vendor",
        adreno_dir,
        svc_dir,
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]
    common_flags = [
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
        "-Wno-unused-function",
    ]

    jobs: list[tuple[dict, Path, list[str], bool]] = []
    for path in [*vendor_c, src_dir / "BaldurA840Core.c"]:
        jobs.append((c_record, path, common_flags, True))
    for name in ("BaldurA840Uc.cpp", "BaldurA840Accel.cpp", "BaldurA840Start.cpp"):
        jobs.append((cxx_record, src_dir / name, common_flags, False))

    objects: list[Path] = []
    for record, path, extra, c_only in jobs:
        if not path.is_file():
            raise SystemExit(f"Missing BaldurA840 source: {path}")
        obj = output / (path.stem + ".o")
        cmd = build_compile_cmd(record, path, obj, includes, extra, c_only=c_only)
        res = subprocess.run(cmd, cwd=record["directory"], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / f"{path.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{path.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(obj.read_bytes(), path.name)
        if path.name == "BaldurA840Accel.cpp":
            late = obj.with_suffix(".late.o")
            defer_constructor(obj, late, "__GLOBAL__sub_I_BaldurA840Accel.cpp")
            target.check_object(late.read_bytes(), path.name + " deferred")
            obj = late
        objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects, "baldur-a840")
    pack_archive_and_invalidate(tree, output / "libBaldurA840.a", objects, "a840")


if __name__ == "__main__":
    main()
