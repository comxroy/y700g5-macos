#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble a Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur) M2 kernel-only
Phase-2 boot_a.img (<= 96 MiB, AVB-preserved).

Pipeline:
  1. Compile dts/baldur.dts (+ soc/sm8850/dts) -> baldur.dtb (native dtc or Docker).
  2. Merge arch/soc/os/board TOML layers via upstream/UniXNU and generate
     Mac17,11 / T6050 Apple Device Tree (baldur.adt), patching interrupt-controller
     `phandle` -> `AAPL,phandle` for XNU IOKit interrupt-parent resolution.
  3. Verify the LZMA-alone kernel carries an explicit 8-byte uncompressed size
     for EDK2 LzmaUefiDecompress (patching 0xffffffffffffffff if needed).
  4. Build a FAT32 payload image (>= 36 MiB) containing:
       \\EFI\\UniXNU\\unixnu.toml
       \\EFI\\UniXNU\\Payloads\\kernel.macho
       \\EFI\\UniXNU\\Payloads\\kernel.macho.adt
  5. Wrap [BootShim(EMBEDDED_PAYLOAD_SIZE)] + [SILICIUM_UEFI-phase2.fd] +
     [FAT32 payload] into stock 2.0.12.088 boot_a.img via scripts/pack-phase2-boot.py.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import lzma
import math
import os
import secrets
import shutil
import struct
import subprocess
import sys
import tempfile
import types
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
UNIXNU_DIR = ROOT / "upstream" / "UniXNU"
DOCKER_IMAGE = "y700g5-uefi-builder:latest"
DEFAULT_STOCK_BOOT = ROOT / "dumps" / "backup-2.0.12.088" / "boot_a.img"
PACK_PHASE2 = ROOT / "scripts" / "pack-phase2-boot.py"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd: list[str], cwd: Path | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=str(cwd) if cwd else None, check=True)


def docker_run(inner_cmd: str) -> None:
    uid = os.getuid()
    gid = os.getgid()
    run([
        "docker", "run", "--rm",
        "-u", f"{uid}:{gid}",
        "-v", f"{ROOT}:/work",
        "-w", "/work",
        DOCKER_IMAGE,
        "bash", "-lc", inner_cmd,
    ])


def compile_dtb(out_dtb: Path) -> Path:
    out_dtb.parent.mkdir(parents=True, exist_ok=True)
    if shutil.which("dtc"):
        run([
            "dtc", "-I", "dts", "-O", "dtb",
            "-i", str(ROOT / "soc" / "sm8850" / "dts"),
            "-o", str(out_dtb),
            str(ROOT / "dts" / "baldur.dts"),
        ])
    else:
        rel = out_dtb.resolve().relative_to(ROOT.resolve())
        docker_run(
            f"dtc -I dts -O dtb -i /work/soc/sm8850/dts -o /work/{rel} /work/dts/baldur.dts"
        )
    return out_dtb


def load_merged_board() -> dict:
    sys.path.insert(0, str(UNIXNU_DIR / "scripts"))
    from unixnu import cli as ux_cli  # type: ignore
    from unixnu import config as ux_config  # type: ignore

    ux_out = ROOT / "out" / "m2-work" / "ux-out"
    ux_out.mkdir(parents=True, exist_ok=True)
    args = ux_cli.parser().parse_args([
        "status", "-D", str(ROOT), "--out", str(ux_out), "--target", "RELEASE",
    ])
    ctx = ux_config.Context(args)
    return ctx.board


def patch_adt_aapl_phandle(adt_bytes: bytes) -> tuple[bytes, int]:
    """Rename `phandle` -> `AAPL,phandle` in Apple Device Tree binary."""
    data = bytearray(adt_bytes)
    changed = 0

    def walk(off: int) -> int:
        nonlocal changed
        n_props, n_children = struct.unpack_from("<II", data, off)
        off += 8
        for _ in range(n_props):
            raw_name = bytes(data[off : off + 32])
            name = raw_name.split(b"\x00", 1)[0]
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
        raise SystemExit(f"ERROR: Malformed ADT: walked {end} != {len(data)}")
    return bytes(data), changed


def inspect_adt_summary(adt_bytes: bytes) -> list[str]:
    """Return a concise summary of top-level nodes and key properties in an ADT."""
    lines: list[str] = []

    def walk(off: int, depth: int) -> int:
        n_props, n_children = struct.unpack_from("<II", adt_bytes, off)
        off += 8
        props: dict[str, bytes] = {}
        for _ in range(n_props):
            name = adt_bytes[off : off + 32].split(b"\x00", 1)[0].decode("ascii", "replace")
            plen = struct.unpack_from("<I", adt_bytes, off + 32)[0]
            val = adt_bytes[off + 36 : off + 36 + plen]
            props[name] = val
            off += 36 + ((plen + 3) & ~3)
        node_name = props.get("name", b"?").split(b"\x00", 1)[0].decode("ascii", "replace")
        extras: list[str] = []
        if "compatible" in props:
            compat = [s.decode("ascii", "replace") for s in props["compatible"].split(b"\x00") if s]
            extras.append(f"compat={compat[:3]}")
        if "AAPL,phandle" in props and len(props["AAPL,phandle"]) == 4:
            extras.append(f"AAPL,phandle={struct.unpack('<I', props['AAPL,phandle'])[0]}")
        if "phandle" in props:
            extras.append("WARNING:raw-phandle")
        if "chip-id" in props and len(props["chip-id"]) == 4:
            extras.append(f"chip-id=0x{struct.unpack('<I', props['chip-id'])[0]:x}")
        if "darwinboot-memory-size" in props and len(props["darwinboot-memory-size"]) == 8:
            extras.append(f"owned-mem=0x{struct.unpack('<Q', props['darwinboot-memory-size'])[0]:x}")
        if "kernel-ctrr-to-be-enabled" in props and len(props["kernel-ctrr-to-be-enabled"]) == 4:
            extras.append(f"ctrr={struct.unpack('<I', props['kernel-ctrr-to-be-enabled'])[0]}")
        if "redistributor-stride" in props and len(props["redistributor-stride"]) == 8:
            extras.append(f"gicr-stride=0x{struct.unpack('<Q', props['redistributor-stride'])[0]:x}")
        if depth <= 2:
            suffix = f" ({', '.join(extras)})" if extras else ""
            lines.append(f"{'  ' * depth}/{node_name}{suffix}")
        for _ in range(n_children):
            off = walk(off, depth + 1)
        return off

    walk(0, 0)
    return lines


def generate_adt(dtb_path: Path, out_adt: Path, unique_chip_id: str) -> Path:
    sys.path.insert(0, str(UNIXNU_DIR / "scripts"))
    from unixnu import devicetree as ux_dt  # type: ignore

    board = load_merged_board()
    raw_adt = ux_dt.generate(
        dtb_path,
        board,
        unique_chip_id=unique_chip_id,
        data=False,
        trust=False,
        addon=False,
        root_policies=False,
    )
    patched_adt, changed = patch_adt_aapl_phandle(raw_adt)
    out_adt.parent.mkdir(parents=True, exist_ok=True)
    out_adt.write_bytes(patched_adt)
    print(f"[+] ADT generated: {out_adt} ({len(patched_adt)} B, AAPL,phandle patched={changed})")
    for line in inspect_adt_summary(patched_adt):
        print("   ", line)
    return out_adt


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
        print(f"[*] LZMA-alone kernel header OK: compressed={len(data)} B, uncompressed={raw_len} B ({raw_len:#x})")
    elif data[:4] in (b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf"):
        print(f"[*] Raw Mach-O kernel: {len(data)} B")
    else:
        raise SystemExit(f"ERROR: unrecognized kernel format ({kernel_path}, magic={data[:8].hex()})")
    return kernel_path


def resolve_bootargs(extra_args: list[str]) -> str:
    sys.path.insert(0, str(ROOT / "tools"))
    from baldur_bootargs import check_bootargs, load_bootargs  # type: ignore

    args = list(load_bootargs())
    for item in extra_args:
        key = item.split("=", 1)[0] if "=" in item else item
        args = [a for a in args if (a.split("=", 1)[0] if "=" in a else a) != key]
        args.append(item)
    return check_bootargs(args, strict=False)


def build_fat32_payload(
    out_fat: Path,
    size_mib: int,
    kernel_path: Path,
    adt_path: Path,
    boot_args: str,
    timeout: int,
) -> Path:
    if size_mib < 36:
        raise SystemExit(f"ERROR: FAT32 requires size_mib >= 36 (got {size_mib})")

    out_fat.parent.mkdir(parents=True, exist_ok=True)
    with out_fat.open("wb") as f:
        f.truncate(size_mib * 1024 * 1024)

    toml_lines = [
        "version = 1",
        "[boot]",
        f"timeout = {timeout}",
        'default = "xnu"',
        "[ui]",
        'title = "Y700 Gen 5 (baldur) macOS 27.3 M2"',
        "[kits]",
        "autoload = false",
        "",
        "[[entry]]",
        'id = "xnu"',
        'title = "Boot macOS 27.3 Kernel (M2)"',
        'type = "xnu"',
        'path = "Payloads/kernel.macho"',
        f'args = "{boot_args}"',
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

    stage_dir = out_fat.parent / "_m2_stage"
    shutil.rmtree(stage_dir, ignore_errors=True)
    stage_dir.mkdir(parents=True, exist_ok=True)
    toml_path = stage_dir / "unixnu.toml"
    toml_path.write_text("\n".join(toml_lines), encoding="utf-8")
    staged_kernel = stage_dir / "kernel.macho"
    staged_adt = stage_dir / "kernel.macho.adt"
    shutil.copy2(kernel_path, staged_kernel)
    shutil.copy2(adt_path, staged_adt)

    try:
        if shutil.which("mformat") and shutil.which("mmd") and shutil.which("mcopy"):
            run(["mformat", "-F", "-i", str(out_fat), "-v", "BALDUR", "::"])
            run(["mmd", "-i", str(out_fat), "::/EFI"])
            run(["mmd", "-i", str(out_fat), "::/EFI/UniXNU"])
            run(["mmd", "-i", str(out_fat), "::/EFI/UniXNU/Payloads"])
            run(["mcopy", "-i", str(out_fat), str(toml_path), "::/EFI/UniXNU/unixnu.toml"])
            run(["mcopy", "-i", str(out_fat), str(staged_kernel), "::/EFI/UniXNU/Payloads/kernel.macho"])
            run(["mcopy", "-i", str(out_fat), str(staged_adt), "::/EFI/UniXNU/Payloads/kernel.macho.adt"])
        else:
            fat_rel = out_fat.resolve().relative_to(ROOT.resolve())
            stage_rel = stage_dir.resolve().relative_to(ROOT.resolve())
            docker_run(
                "set -euo pipefail\n"
                f"mformat -F -i /work/{fat_rel} -v BALDUR ::\n"
                f"mmd -i /work/{fat_rel} ::/EFI\n"
                f"mmd -i /work/{fat_rel} ::/EFI/UniXNU\n"
                f"mmd -i /work/{fat_rel} ::/EFI/UniXNU/Payloads\n"
                f"mcopy -i /work/{fat_rel} /work/{stage_rel}/unixnu.toml ::/EFI/UniXNU/unixnu.toml\n"
                f"mcopy -i /work/{fat_rel} /work/{stage_rel}/kernel.macho ::/EFI/UniXNU/Payloads/kernel.macho\n"
                f"mcopy -i /work/{fat_rel} /work/{stage_rel}/kernel.macho.adt ::/EFI/UniXNU/Payloads/kernel.macho.adt\n"
                f"mdir -i /work/{fat_rel} ::/EFI/UniXNU ::/EFI/UniXNU/Payloads\n"
            )
    finally:
        shutil.rmtree(stage_dir, ignore_errors=True)

    return out_fat


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--kernel", type=Path, help="Decrypted kernel.macho.lzma (or raw kernel.macho)")
    ap.add_argument("--target", default="RELEASE", choices=["RELEASE", "DEBUG"])
    ap.add_argument("--payload-mib", type=int, default=40, help="FAT32 payload size in MiB (>= 36, default 40)")
    ap.add_argument("--timeout", type=int, default=5, help="UniXNU boot menu auto-boot timeout in seconds")
    ap.add_argument("--extra-args", default="", help="Space-separated extra/override kernel boot-args")
    ap.add_argument("--unique-chip-id", default="", help="16-hex-digit platform seed (random if omitted)")
    ap.add_argument("--stock-boot", type=Path, default=DEFAULT_STOCK_BOOT)
    ap.add_argument("--out", type=Path, default=ROOT / "out" / "uefi" / "tb323fu-macos27-m2-boot_a.img")
    ap.add_argument("--adt-only", action="store_true", help="Only compile DTB and generate/inspect baldur.adt")
    args = ap.parse_args()

    chip_id = args.unique_chip_id.strip() or os.environ.get("UNIXNU_UNIQUE_CHIP_ID", "").strip()
    if not chip_id:
        chip_id = secrets.token_hex(8)
        print(f"[*] Generated ephemeral M2 platform seed (non-persisted): {chip_id[:4]}...{chip_id[-4:]}")
    if len(chip_id) != 16 or not all(c in "0123456789abcdefABCDEF" for c in chip_id) or chip_id == "0" * 16:
        raise SystemExit("ERROR: --unique-chip-id must be 16 non-zero hex characters")

    work_dir = ROOT / "out" / "m2-work"
    work_dir.mkdir(parents=True, exist_ok=True)
    dtb_path = compile_dtb(work_dir / "baldur.dtb")
    adt_path = generate_adt(dtb_path, work_dir / "baldur.adt", chip_id)

    if args.adt_only:
        return

    if not args.kernel or not args.kernel.is_file():
        raise SystemExit("ERROR: --kernel <path-to-kernel.macho.lzma> is required (or use --adt-only)")

    kernel_in = ensure_edk2_lzma_header(args.kernel.resolve(), work_dir)
    boot_args = resolve_bootargs(args.extra_args.split() if args.extra_args.strip() else [])
    print(f"[*] kernel boot-args ({len(boot_args)} B): {boot_args}")

    needed_mib = int(math.ceil((kernel_in.stat().st_size + adt_path.stat().st_size) / (1024 * 1024))) + 6
    payload_mib = max(36, args.payload_mib, needed_mib)
    if payload_mib > 90:
        raise SystemExit(f"ERROR: payload_mib={payload_mib} exceeds 90 MiB safe raw FAT32 budget for 96 MiB boot_a")

    fat_path = work_dir / "baldur-m2-payload.fat32"
    build_fat32_payload(fat_path, payload_mib, kernel_in, adt_path, boot_args, args.timeout)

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
        "kernel_sha256": sha256_file(kernel_in),
        "adt_sha256": sha256_file(adt_path),
        "payload_mib": payload_mib,
        "boot_args": boot_args,
        "timeout": args.timeout,
    }
    report_path = args.out.with_suffix(".json")
    report_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"[+] M2 boot report: {report_path}")


if __name__ == "__main__":
    main()
