#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the baldur (SM8850P, TB323FU) ArmCpu static archive.

Called by the UniXNU archive plan (`[kernel] archives` in board.toml) as

    python3 scripts/build-baldur-armcpu.py

with cwd = the resolved UniXNU build tree, UNIXNU_DEVICE pointing at this
device repository and the XNU compile-record tree already populated under
build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837.

Replaces the generic component:ArmCpu archive with the SM8850P-verified
implementation from package/BaldurArmCpu:
  * MPIDR Aff2 0xffffff mask (P-cluster 0x10000 / 0x10100),
  * GICv3 GICD 0x17000000 / GICR 0x17080000 stride 0x40000,
  * kSgiPpiEnable 0x0800ffff (SGI 1 cross-CPU IPI restored),
  * dc civac clean to PoC before PSCI CPU_ON,
  * armcpu-spi-ipi=1 / armcpu-self-ipi=1 support.

Output: {tree}/build/baldur-armcpu/libBaldurArmCpu.a and, because XNU_ARMCPU=1
force_loads {tree}/build/armcpu/libArmCpu.a, the same archive installed there
in place of the generic component:ArmCpu product (run after component:ArmCpu).
"""
from __future__ import annotations

import importlib.util
import json
import os
import struct
import subprocess
from pathlib import Path

XNU_OBJ_DIR = Path("build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837")
COMPILE_RECORD = "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
ARCHIVE_DIR = Path("build/baldur-armcpu")
ARCHIVE_NAME = "libBaldurArmCpu.a"
STAMP_NAME = "armcpu"


def load_helper(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise SystemExit(f"cannot load {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def resolve_context() -> tuple[Path, Path, Path]:
    """(device repository, resolved XNU tree, UniXNU framework root)."""
    device = Path(os.environ["UNIXNU_DEVICE"]).resolve()
    tree = Path.cwd().resolve()
    catalog = tree / "components.toml"
    if not catalog.is_symlink():
        raise SystemExit(
            "Expected UniXNU components.toml symlink in the resolved build tree "
            f"({tree}); run this script from the archive plan of `unixnu build kernel`."
        )
    framework = catalog.resolve().parent
    if not (device / "board.toml").is_file():
        raise SystemExit(f"UNIXNU_DEVICE={device} does not look like a device repository")
    return device, tree, framework


def load_compile_record(tree: Path, rel: str) -> dict:
    path = tree / XNU_OBJ_DIR / rel
    if not path.is_file():
        raise SystemExit(
            f"Missing XNU compile record: {path}\n"
            "  Build the native XNU kernel (build-xnu-4k-baseline.sh) before the archives."
        )
    return json.loads(path.read_text().strip().rstrip(","))


def build_compile_cmd(
    record: dict,
    source: Path,
    output: Path,
    include_dirs: list[Path],
    extra_flags: list[str],
    *,
    c_only: bool = False,
) -> list[str]:
    """Replay the XNU compile command of one record against a board source file."""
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
    """Drop the linked kernel so the next link picks up the new archive."""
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
    stamp = archive.parent / f".baldur-{STAMP_NAME}-link-input.json"
    previous = json.loads(stamp.read_text()).get("archive_sha256") if stamp.is_file() else None
    if previous != digest:
        invalidate_kernel_links(tree)
    stamp.write_text(json.dumps({"archive": str(archive), "archive_sha256": digest}, indent=2) + "\n")
    print(f"archive: {archive.name} sha256={digest[:16]}... ({archive.stat().st_size} bytes)")


def main() -> None:
    device, tree, framework = resolve_context()
    record = load_compile_record(tree, COMPILE_RECORD)
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")

    src_dir = tree / "package/BaldurArmCpu"
    if not src_dir.is_dir():
        src_dir = device / "package/BaldurArmCpu"
    if not (src_dir / "ArmCpu.cpp").is_file():
        raise SystemExit(f"BaldurArmCpu sources not found under {src_dir}")

    out_dir = tree / ARCHIVE_DIR
    out_dir.mkdir(parents=True, exist_ok=True)
    obj = out_dir / "ArmCpu.o"

    cmd = build_compile_cmd(
        record,
        src_dir / "ArmCpu.cpp",
        obj,
        [src_dir],
        ["-DTARGET_OS_OSX=1", "-DUNIXNU_SM8850=1", "-DUNIXNU_BALDUR=1"],
    )
    subprocess.run(cmd, cwd=record["directory"], check=True)
    target.check_object(obj.read_bytes(), "ArmCpu.cpp")

    # Sanity: the SM8850P fixes must be in the object's source build, not an old archive.
    data = obj.read_bytes()
    if struct.unpack_from("<I", data)[0] != 0xFEEDFACF:
        raise SystemExit("ArmCpu.o is not a 64-bit Mach-O object")

    pack_archive(tree, out_dir / ARCHIVE_NAME, [obj])
    # XNU_ARMCPU=1 force_loads {tree}/build/armcpu/libArmCpu.a (the
    # component:ArmCpu product).  This board command is ordered after
    # component:ArmCpu and replaces that archive in place, the same way
    # scripts/build-tb322fc-armcpu.py does.
    canonical = tree / "build/armcpu/libArmCpu.a"
    canonical.parent.mkdir(parents=True, exist_ok=True)
    canonical.write_bytes((out_dir / ARCHIVE_NAME).read_bytes())
    print(f"installed: {canonical} (sha256={sha256_file(canonical)[:16]}...)")
    print(f"BaldurArmCpu built from {src_dir}")


if __name__ == "__main__":
    main()
