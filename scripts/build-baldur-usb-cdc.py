#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the baldur (TB323FU / SM8850P) DWC3 USB CDC-ACM console archive.

Called by the UniXNU archive plan as `python3 scripts/build-baldur-usb-cdc.py`
(cwd = resolved UniXNU build tree, UNIXNU_DEVICE = this device repository).

Compiles package/BaldurUsbCdc/Dwc3.c + baldur_usb_cdc.c against the XNU
compile record of osfmk/DEVELOPMENT/startup.o.json and packs

    {tree}/build/baldur-usb-cdc/libBaldurUsbCdc.a

which exports baldur_usb_cdc_init() and baldur_usb_cdc_putc(int).
"""
from __future__ import annotations

import importlib.util
import json
import os
import subprocess
from pathlib import Path

XNU_OBJ_DIR = Path("build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837")
COMPILE_RECORD = "osfmk/DEVELOPMENT/startup.o.json"
ARCHIVE_DIR = Path("build/baldur-usb-cdc")
ARCHIVE_NAME = "libBaldurUsbCdc.a"
SOURCES = ("Dwc3.c", "baldur_usb_cdc.c")


def load_helper(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise SystemExit(f"cannot load {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def resolve_context() -> tuple[Path, Path, Path]:
    device = Path(os.environ["UNIXNU_DEVICE"]).resolve()
    tree = Path.cwd().resolve()
    catalog = tree / "components.toml"
    if not catalog.is_symlink():
        raise SystemExit(
            "Expected UniXNU components.toml symlink in the resolved build tree "
            f"({tree}); run this script from the archive plan of `unixnu build kernel`."
        )
    if not (device / "board.toml").is_file():
        raise SystemExit(f"UNIXNU_DEVICE={device} does not look like a device repository")
    return device, tree, catalog.resolve().parent


def load_compile_record(tree: Path, rel: str) -> dict:
    path = tree / XNU_OBJ_DIR / rel
    if not path.is_file():
        raise SystemExit(
            f"Missing XNU compile record: {path}\n"
            "  Build the native XNU kernel (build-xnu-4k-baseline.sh) before the archives."
        )
    return json.loads(path.read_text().strip().rstrip(","))


def build_compile_cmd(record: dict, source: Path, output: Path,
                      include_dirs: list[Path], extra_flags: list[str],
                      *, c_only: bool = False) -> list[str]:
    args = record["arguments"]
    cmd: list[str] = []
    i = 0
    replaced = False
    while i < len(args):
        val = args[i]
        if val == record["file"]:
            cmd.append(str(source))
            replaced = True
        elif val == "-o":
            cmd.extend(["-o", str(output)])
            i += 1
        elif val in ("-MF", "-MT", "-MQ", "-MJ"):
            i += 1
        elif val in ("-MD", "-MMD", "-MP"):
            pass
        elif val == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif val.startswith("--target="):
            cmd.append("--target=arm64e-apple-ios27.0")
        elif not val.startswith("-W"):
            cmd.append(val)
        i += 1
    if not replaced:
        raise SystemExit("XNU compile record did not contain its source file argument")
    base_warn = ["-Wall", "-Wextra", "-Wno-unused-parameter", "-mgeneral-regs-only"]
    if not c_only:
        base_warn += [
            "-Wno-c99-designator",
            "-Wno-reorder-init-list",
            "-Wno-deprecated-enum-enum-conversion",
            "-Wno-unnecessary-virtual-specifier",
        ]
    cmd += extra_flags + base_warn
    for inc in include_dirs:
        cmd += ["-I", str(inc)]
    cmd += ["-MD", "-MF", str(output.with_suffix(".d"))]
    return cmd


def sha256_file(path: Path) -> str:
    import hashlib

    return hashlib.sha256(path.read_bytes()).hexdigest()


def invalidate_kernel_links(tree: Path) -> None:
    kernel_dir = tree / XNU_OBJ_DIR
    for name in (
        "mach.development.bcm2837",
        "mach.development.bcm2837.unstripped",
        "mach.development.bcm2837.unstripped.noctf",
    ):
        (kernel_dir / name).unlink(missing_ok=True)


def pack_archive(tree: Path, archive: Path, objects: list[Path]) -> None:
    archive.parent.mkdir(parents=True, exist_ok=True)
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), *[str(o) for o in objects]], check=True)
    digest = sha256_file(archive)
    stamp = archive.parent / ".baldur-usb-cdc-link-input.json"
    previous = json.loads(stamp.read_text()).get("archive_sha256") if stamp.is_file() else None
    if previous != digest:
        invalidate_kernel_links(tree)
    stamp.write_text(json.dumps({"archive": str(archive), "archive_sha256": digest}, indent=2) + "\n")
    print(f"archive: {archive.name} sha256={digest[:16]}... ({archive.stat().st_size} bytes)")


def main() -> None:
    device, tree, framework = resolve_context()
    record = load_compile_record(tree, COMPILE_RECORD)
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")

    src_dir = tree / "package/BaldurUsbCdc"
    if not src_dir.is_dir():
        src_dir = device / "package/BaldurUsbCdc"

    include_dirs = [src_dir]
    xnu_bsd = tree / ".cache/xnu-work/bsd"
    if xnu_bsd.is_dir():
        include_dirs.append(xnu_bsd)
    soc_include = device / "soc/sm8850/include"
    if soc_include.is_dir():
        include_dirs.append(soc_include)

    out_dir = tree / ARCHIVE_DIR
    out_dir.mkdir(parents=True, exist_ok=True)

    objects: list[Path] = []
    for name in SOURCES:
        source = src_dir / name
        if not source.is_file():
            raise SystemExit(f"BaldurUsbCdc source missing: {source}")
        obj = out_dir / (source.stem + ".o")
        cmd = build_compile_cmd(
            record,
            source,
            obj,
            include_dirs,
            ["-O2", "-DTARGET_OS_OSX=1", "-DUNIXNU_SM8850=1", "-DUNIXNU_BALDUR=1"],
            c_only=True,
        )
        subprocess.run(cmd, cwd=record["directory"], check=True)
        target.check_object(obj.read_bytes(), name)
        objects.append(obj)

    pack_archive(tree, out_dir / ARCHIVE_NAME, objects)
    print(f"BaldurUsbCdc built from {src_dir}")


if __name__ == "__main__":
    main()
