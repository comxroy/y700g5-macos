#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble a Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur) M3 Stage-2
macOS 27.3 SoftMetal desktop boot_a.img (<= 96 MiB, AVB-preserved).

Takes the decrypted Stage-2 artifacts produced by macos-m3-release.yml:
  - kernel.macho.lzma
  - kernel.macho.vroot
  - kernel.macho.trustcache
  - kernel.macho.gpuaddon
  - data.dbr
  - baldur.adt
Builds a FAT32 payload image containing \\EFI\\UniXNU\\unixnu.toml and all
Payloads/* files, then wraps [BootShim] + [SILICIUM_UEFI-phase2-RELEASE.fd] +
[FAT32 payload] into stock 2.0.12.088 boot_a.img via scripts/pack-phase2-boot.py.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import lzma
import math
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DOCKER_IMAGE = "y700g5-uefi-builder:latest"
DEFAULT_STOCK_BOOT = ROOT / "dumps" / "backup-2.0.12.088" / "boot_a.img"
PACK_PHASE2 = ROOT / "scripts" / "pack-phase2-boot.py"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd: list[str]) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True)


def docker_run(inner_cmd: str) -> None:
    run([
        "docker", "run", "--rm",
        "-u", f"{os.getuid()}:{os.getgid()}",
        "-v", f"{ROOT}:/work",
        "-w", "/work",
        DOCKER_IMAGE,
        "bash", "-lc", inner_cmd,
    ])


def ensure_edk2_lzma_header(kernel_path: Path, work_dir: Path) -> Path:
    data = kernel_path.read_bytes()
    if len(data) >= 13 and data[0] == 0x5D and data[5:13] == b"\xff" * 8:
        raw_len = len(lzma.decompress(data, format=lzma.FORMAT_ALONE))
        patched = bytearray(data)
        patched[5:13] = struct.pack("<Q", raw_len)
        fixed = work_dir / "kernel.macho.edk2.lzma"
        fixed.write_bytes(bytes(patched))
        print(f"[*] Patched LZMA-alone uncompressed size header: {raw_len} B ({raw_len:#x})")
        return fixed
    if len(data) >= 13 and data[0] == 0x5D:
        raw_len = struct.unpack_from("<Q", data, 5)[0]
        print(f"[*] LZMA-alone kernel OK: compressed={len(data)} B, uncompressed={raw_len} B ({raw_len:#x})")
        return kernel_path
    raise SystemExit(f"ERROR: unexpected kernel header in {kernel_path}")


def ensure_adt_aapl_phandle(adt_path: Path, work_dir: Path) -> Path:
    data = bytearray(adt_path.read_bytes())
    changed = 0

    def walk(off: int) -> int:
        nonlocal changed
        n_props, n_children = struct.unpack_from("<II", data, off)
        off += 8
        for _ in range(n_props):
            name = bytes(data[off : off + 32]).split(b"\x00", 1)[0]
            plen = struct.unpack_from("<I", data, off + 32)[0]
            if name == b"phandle":
                data[off : off + 32] = b"AAPL,phandle".ljust(32, b"\x00")
                changed += 1
            off += 36 + ((plen + 3) & ~3)
        for _ in range(n_children):
            off = walk(off)
        return off

    end = walk(0)
    if end != len(data):
        raise SystemExit(f"ERROR: Malformed ADT {adt_path}: walked {end} != {len(data)}")
    if changed:
        fixed = work_dir / "baldur.aapl.adt"
        fixed.write_bytes(bytes(data))
        print(f"[*] Patched ADT phandle -> AAPL,phandle ({changed})")
        return fixed
    print(f"[*] ADT AAPL,phandle already present ({len(data)} B)")
    return adt_path


def resolve_bootargs(root_partition: str, extra_args: list[str]) -> str:
    sys.path.insert(0, str(ROOT / "tools"))
    from baldur_bootargs import check_bootargs, load_bootargs  # type: ignore

    args = [
        f"baldur-root-partition={root_partition}" if a.startswith("baldur-root-partition=") else a
        for a in load_bootargs()
    ]
    for item in extra_args:
        key = item.split("=", 1)[0] if "=" in item else item
        args = [a for a in args if (a.split("=", 1)[0] if "=" in a else a) != key]
        args.append(item)
    return check_bootargs(args, strict=not extra_args, require_storage=not extra_args)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--stage-dir", type=Path, required=True,
                    help="Directory containing decrypted kernel.macho.lzma, .vroot, .trustcache, .gpuaddon, data.dbr, baldur.adt")
    ap.add_argument("--target", default="RELEASE", choices=["RELEASE", "DEBUG"])
    ap.add_argument("--root-partition", default="unixnu")
    ap.add_argument("--timeout", type=int, default=5)
    ap.add_argument("--payload-mib", type=int, default=80)
    ap.add_argument("--extra-args", default="")
    ap.add_argument("--stock-boot", type=Path, default=DEFAULT_STOCK_BOOT)
    ap.add_argument("--out", type=Path, default=ROOT / "out" / "uefi" / "tb323fu-macos27-m3-boot_a.img")
    args = ap.parse_args()

    sdir = args.stage_dir.resolve()
    required = {
        "kernel": sdir / "kernel.macho.lzma",
        "vroot": sdir / "kernel.macho.vroot",
        "trustcache": sdir / "kernel.macho.trustcache",
        "gpuaddon": sdir / "kernel.macho.gpuaddon",
        "data_dbr": sdir / "data.dbr",
        "adt": sdir / "baldur.adt",
    }
    for name, path in required.items():
        if not path.is_file():
            raise SystemExit(f"ERROR: missing Stage-2 input {name}: {path}")

    work_dir = ROOT / "out" / "m3-work"
    stage_dir = work_dir / "_m3_stage"
    shutil.rmtree(stage_dir, ignore_errors=True)
    stage_dir.mkdir(parents=True, exist_ok=True)

    kernel_in = ensure_edk2_lzma_header(required["kernel"], work_dir)
    adt_in = ensure_adt_aapl_phandle(required["adt"], work_dir)
    boot_args = resolve_bootargs(args.root_partition, args.extra_args.split() if args.extra_args.strip() else [])
    print(f"[*] M3 boot-args ({len(boot_args)} B): {boot_args}")

    toml_lines = [
        "version = 1",
        "[boot]",
        f"timeout = {args.timeout}",
        'default = "xnu"',
        "[ui]",
        'title = "Y700 Gen 5 (baldur) macOS 27.3"',
        "[kits]",
        "autoload = false",
        "",
        "[[entry]]",
        'id = "xnu"',
        'title = "Boot macOS 27.3"',
        'type = "xnu"',
        'path = "Payloads/kernel.macho"',
        'initrd = "Payloads/scratch-data.img"',
        f'args = "{boot_args}"',
        "",
        "[[entry]]",
        'id = "install"',
        'title = "Initialize macOS Data and Boot"',
        'type = "xnu"',
        'path = "Payloads/kernel.macho"',
        'initrd = "Payloads/scratch-data.img"',
        f'args = "{boot_args} data-reset=1"',
        "",
        "[[entry]]",
        'id = "reset"',
        'title = "Restart Device"',
        'type = "action"',
        'action = "reset"',
        "",
        "[[entry]]",
        'id = "shutdown"',
        'title = "Power Off"',
        'type = "action"',
        'action = "shutdown"',
        "",
    ]
    (stage_dir / "unixnu.toml").write_text("\n".join(toml_lines), encoding="utf-8")

    staged_files = [
        (kernel_in, "kernel.macho"),
        (adt_in, "kernel.macho.adt"),
        (required["vroot"], "kernel.macho.vroot"),
        (required["trustcache"], "kernel.macho.trustcache"),
        (required["gpuaddon"], "kernel.macho.gpuaddon"),
        (required["data_dbr"], "scratch-data.img"),
    ]
    total_bytes = 0
    for src, dst_name in staged_files:
        shutil.copy2(src, stage_dir / dst_name)
        sz = src.stat().st_size
        total_bytes += sz
        print(f"    stage {dst_name:24s} {sz / (1 << 20):6.2f} MiB")

    needed_mib = int(math.ceil(total_bytes / (1 << 20))) + 6
    payload_mib = max(36, args.payload_mib, needed_mib)
    if payload_mib > 90:
        raise SystemExit(f"ERROR: payload_mib={payload_mib} exceeds 90 MiB safe raw FAT32 ceiling for 96 MiB boot_a")

    fat_path = work_dir / "baldur-m3-payload.fat32"
    with fat_path.open("wb") as f:
        f.truncate(payload_mib * 1024 * 1024)

    try:
        if shutil.which("mformat") and shutil.which("mmd") and shutil.which("mcopy"):
            run(["mformat", "-F", "-i", str(fat_path), "-v", "BALDUR", "::"])
            run(["mmd", "-i", str(fat_path), "::/EFI"])
            run(["mmd", "-i", str(fat_path), "::/EFI/UniXNU"])
            run(["mmd", "-i", str(fat_path), "::/EFI/UniXNU/Payloads"])
            run(["mcopy", "-i", str(fat_path), str(stage_dir / "unixnu.toml"), "::/EFI/UniXNU/unixnu.toml"])
            for _, dst_name in staged_files:
                run(["mcopy", "-i", str(fat_path), str(stage_dir / dst_name), f"::/EFI/UniXNU/Payloads/{dst_name}"])
        else:
            fat_rel = fat_path.resolve().relative_to(ROOT.resolve())
            stg_rel = stage_dir.resolve().relative_to(ROOT.resolve())
            copies = "\n".join(
                f"mcopy -i /work/{fat_rel} /work/{stg_rel}/{dst_name} ::/EFI/UniXNU/Payloads/{dst_name}"
                for _, dst_name in staged_files
            )
            docker_run(
                "set -euo pipefail\n"
                f"mformat -F -i /work/{fat_rel} -v BALDUR ::\n"
                f"mmd -i /work/{fat_rel} ::/EFI\n"
                f"mmd -i /work/{fat_rel} ::/EFI/UniXNU\n"
                f"mmd -i /work/{fat_rel} ::/EFI/UniXNU/Payloads\n"
                f"mcopy -i /work/{fat_rel} /work/{stg_rel}/unixnu.toml ::/EFI/UniXNU/unixnu.toml\n"
                f"{copies}\n"
                f"mdir -i /work/{fat_rel} ::/EFI/UniXNU ::/EFI/UniXNU/Payloads\n"
            )
    finally:
        shutil.rmtree(stage_dir, ignore_errors=True)

    run([
        sys.executable, str(PACK_PHASE2),
        "--target", args.target,
        "--payload", str(fat_path),
        "--stock-boot", str(args.stock_boot),
        "--out", str(args.out),
    ])

    report = {
        "boot_img": str(args.out),
        "boot_img_sha256": sha256_file(args.out),
        "payload_mib": payload_mib,
        "root_partition": args.root_partition,
        "boot_args": boot_args,
    }
    args.out.with_suffix(".json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"[+] M3 Stage-2 boot_a OK: {args.out} (sha256={report['boot_img_sha256']})")


if __name__ == "__main__":
    main()
