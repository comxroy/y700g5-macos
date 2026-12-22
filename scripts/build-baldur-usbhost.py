#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR (TB323FU / SM8850P) DWC3 xHCI USB Host archive (libBaldurUsbHost.a).

Generates BaldurXhciSlots.h from the pinned 26C5035r kernelcache, compiles
BaldurXhciHost.cpp and deferred BaldurUsbHost.cpp against
iokit/DEVELOPMENT/IOPlatformExpert.cpo.json, coalesces weak symbols for arm64e
-fixup_chains, and packs build/baldur-usbhost/libBaldurUsbHost.a.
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
from baldur_xhci_abi import emit_xhci_slots


def main() -> None:
    device, tree, framework, lock = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")

    src_dir = device / "package/BaldurUsbHost"
    if not src_dir.is_dir():
        raise SystemExit(f"Missing BaldurUsbHost sources under {src_dir}")

    output = tree / "build/baldur-usbhost"
    output.mkdir(parents=True, exist_ok=True)

    emit_xhci_slots(framework, device, lock, output / "BaldurXhciSlots.h")

    includes = [
        output,
        src_dir,
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]
    cxx_flags = [
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
        "-Wno-unused-function",
    ]

    objects: list[Path] = []
    for name in ("BaldurXhciHost.cpp", "BaldurUsbHost.cpp"):
        path = src_dir / name
        if not path.is_file():
            raise SystemExit(f"Missing BaldurUsbHost source: {path}")
        obj = output / (path.stem + ".o")
        cmd = build_compile_cmd(cxx_record, path, obj, includes, cxx_flags, c_only=False)
        res = subprocess.run(
            cmd,
            cwd=cxx_record["directory"],
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        (output / f"{path.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{path.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(obj.read_bytes(), path.name)
        if path.name == "BaldurUsbHost.cpp":
            late = obj.with_suffix(".late.o")
            defer_constructor(obj, late, "__GLOBAL__sub_I_BaldurUsbHost.cpp")
            target.check_object(late.read_bytes(), path.name + " deferred")
            obj = late
        objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects, "baldur-usbhost")
    pack_archive_and_invalidate(tree, output / "libBaldurUsbHost.a", objects, "usbhost")


if __name__ == "__main__":
    main()
