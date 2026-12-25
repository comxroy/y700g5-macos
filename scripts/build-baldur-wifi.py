#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR (TB323FU / SM8850P) WCN7860 Peach Wi-Fi static kernel archive (libBaldurWifi.a).

Compiles vendor Peach*.c + BaldurWifiCore.c against bsd/DEVELOPMENT/bsd_init.o.json
and BaldurWifiPlat.cpp against iokit/DEVELOPMENT/IOPlatformExpert.cpo.json.
Reuses ArmSmmu4K* symbols already compiled in libBaldurA840.a (header-only include).
"""
from __future__ import annotations

import concurrent.futures
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from baldur_archive_util import (
    build_compile_cmd,
    coalesce_weak_for_fixup_chains,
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

    src_dir = device / "package/BaldurWifi"
    vendor_dir = src_dir / "vendor"
    if not vendor_dir.is_dir():
        raise SystemExit(f"Missing BaldurWifi vendor sources under {vendor_dir}")

    smmu_dir = device / "package/BaldurA840/vendor"
    if not (smmu_dir / "ArmSmmu4KStreams.h").is_file():
        raise SystemExit(f"Missing ArmSmmu4KStreams.h under {smmu_dir}")

    svc_dir = device / "package/BaldurMacos27Services"
    if not (svc_dir / "BaldurAddonFw.h").is_file():
        raise SystemExit(f"Missing BaldurAddonFw.h under {svc_dir}")

    output = tree / "build/baldur-wifi"
    output.mkdir(parents=True, exist_ok=True)

    includes = [
        src_dir,
        vendor_dir,
        smmu_dir,
        svc_dir,
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
        tree / ".cache/xnu-work/bsd",
    ]
    c_flags = [
        "-Os",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
        "-Wno-unused-function",
        "-Wno-implicit-fallthrough",
        "-Wno-pointer-sign",
        "-Wno-cast-qual",
        "-Wno-strict-prototypes",
    ]
    cxx_flags = [
        "-Os",
        "-Dconstinit=",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
        "-Wno-unused-function",
    ]

    vendor_c = sorted(vendor_dir.glob("Peach*.c"))
    if not vendor_c:
        raise SystemExit(f"No Peach*.c sources under {vendor_dir}")

    jobs: list[tuple[dict, Path, Path, list[str], bool]] = []
    for path in [*vendor_c, src_dir / "BaldurWifiCore.c"]:
        jobs.append((c_record, path, output / f"{path.stem}.o", c_flags, True))
    jobs.append((cxx_record, src_dir / "BaldurWifiPlat.cpp", output / "BaldurWifiPlat.o", cxx_flags, False))

    for _, src_path, _, _, _ in jobs:
        if not src_path.is_file():
            raise SystemExit(f"Missing BaldurWifi source: {src_path}")

    def compile_one(item):
        record, src, obj, extra, c_only = item
        cmd = build_compile_cmd(record, src, obj, includes, extra, c_only=c_only)
        res = subprocess.run(cmd, cwd=record["directory"], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / f"{src.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{src.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(obj.read_bytes(), src.name)
        return obj

    max_workers = int(os.environ.get("JOBS", "4"))
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, max_workers)) as pool:
        objects = list(pool.map(compile_one, jobs))

    coalesce_weak_for_fixup_chains(tree, output, objects, "baldur-wifi")
    pack_archive_and_invalidate(tree, output / "libBaldurWifi.a", objects, "wifi")


if __name__ == "__main__":
    main()
