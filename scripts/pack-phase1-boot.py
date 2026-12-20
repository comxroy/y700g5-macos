#!/usr/bin/env python3
"""
Verify and pack Lenovo Legion Y700 Gen 5 (TB323FU / baldur) Phase 1 UniXNU UEFI
menu test image into stock ZUXOS 2.0.12.088 boot_a.img (Android header v4,
ramdisk_size=0, stock GKI boot signature + stock vbmeta + adjusted AVBf footer).
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
UEFIEXTRACT = ROOT / "tools" / "bin" / "uefiextract"
REPACK_TOOL = ROOT / "upstream" / "tb323fu-linux" / "tools" / "boot-repack-kernel.py"
DEFAULT_STOCK_BOOT = ROOT / "dumps" / "backup-2.0.12.088" / "boot_a.img"

REQUIRED_GUIDS = {
    "BaldurSec": "9AFFB503-E643-4141-8B90-17E8588B1D35",
    "BaldurButtonsDxe": "7C3E5A91-2F4B-4D8E-B1A6-9D5C0E7F2A83",
    "BaldurRamDiskDxe": "4C7E9A12-3D8B-4F51-B2A4-9E1C7D0F53B8",
    "Phase1MenuFat": "6A6B6F43-2AE5-4A7E-9C4E-7C9A9136D2B0",
    "UniXNU": "9B665204-A133-47A2-9396-9E2B370A4E25",
    "UniXNUDxe": "29B950CF-586D-49EA-9D71-F88645CCDAF6",
    "DarwinBoot": "1B64AF87-8415-4B57-9B16-680D70913B9F",
    "UniXNURamDiskDxe": "75CA63AD-FBAE-4A06-92A0-F937C671251D",
    "SimpleFbDxe": "SimpleFbDxe",
    "Fat": "961578FE-B6B7-44C3-AF35-6BC705CD2B1F",
}
FORBIDDEN_PHASE1_GUIDS = {
    "UFSDxe": "0D35CD8E-97EA-4F9A-96AF-0F0D89F76567",
    # Qualcomm closed-source ButtonsDxe must never come back (BaldurButtonsDxe is ours)
    "Qcom ButtonsDxe": "5BD181DB-0487-4F1A-AE73-820E165611B3",
}
FORBIDDEN_CLOSED_SOURCE_NAMES = (
    "CLOCKDXE",
    "PMICDXELA",
    "HALIOMMUDXE",
    "ARMSMMUDETACH",
)


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_fd(fd_path: Path, work_dir: Path) -> None:
    check_dir = work_dir / "fv_check"
    if check_dir.exists():
        shutil.rmtree(check_dir)
    check_dir.mkdir(parents=True)
    fd_copy = check_dir / fd_path.name
    shutil.copy2(fd_path, fd_copy)
    subprocess.run([str(UEFIEXTRACT), str(fd_copy), "report"], check=False, capture_output=True)
    report_path = Path(str(fd_copy) + ".report.txt")
    if not report_path.exists():
        sys.exit(f"ERROR: UEFIExtract did not generate report for {fd_path}")
    report_upper = report_path.read_text(errors="ignore").upper()

    ok = True
    for name, needle in REQUIRED_GUIDS.items():
        found = needle.upper() in report_upper
        print(f"  [{'OK' if found else 'FAIL'}] required module {name} ({needle})")
        if not found:
            ok = False
    for name, needle in FORBIDDEN_PHASE1_GUIDS.items():
        found = needle.upper() in report_upper
        print(f"  [{'FAIL' if found else 'OK'}] Phase-1 excluded module {name} ({needle})")
        if found:
            ok = False
    for name in FORBIDDEN_CLOSED_SOURCE_NAMES:
        found = name in report_upper
        print(f"  [{'FAIL' if found else 'OK'}] zero closed-source DXE: {name}")
        if found:
            ok = False
    if not ok:
        sys.exit("ERROR: FV GUID verification failed!")


def verify_shim(shim: bytes, fd_size: int) -> None:
    if len(shim) < 64 or shim[56:60] != b"ARM\x64":
        sys.exit("ERROR: BaldurBootShim missing ARM64 magic")
    text_off, img_size, flags = struct.unpack_from("<QQQ", shim, 8)
    expected_size = len(shim) + fd_size
    if text_off != 0 or flags != 0xA or img_size != expected_size:
        sys.exit(
            f"ERROR: unexpected BootShim header: text_off={text_off:#x} "
            f"img_size={img_size:#x} (want {expected_size:#x}) flags={flags:#x}"
        )
    # BootShim.S pads _Payload to a 4 KiB boundary (offset 0x1000) so the FD is
    # page aligned after the shim (Phase 2 puts the payload at shim + FD_SIZE).
    if len(shim) % 4096 != 0 or expected_size % 4096 != 0:
        sys.exit(
            f"ERROR: BootShim/FD not 4 KiB aligned: shim={len(shim):#x} fd={fd_size:#x}"
        )
    print(f"  [OK] BaldurBootShim header: len={len(shim)} text_off=0x0 img_size={img_size:#x} flags=0xa")


def verify_repacked_boot(out_img: Path, expected_raw_kernel: bytes, stock_size: int) -> None:
    data = out_img.read_bytes()
    if len(data) != stock_size:
        sys.exit(f"ERROR: output size {len(data)} != stock size {stock_size}")
    if data[:8] != b"ANDROID!":
        sys.exit("ERROR: missing ANDROID! magic")
    ksize, rsize, _, hdr_size = struct.unpack_from("<IIII", data, 8)
    hdr_ver = struct.unpack_from("<I", data, 40)[0]
    if hdr_ver != 4 or rsize != 0:
        sys.exit(f"ERROR: unexpected header v{hdr_ver} ramdisk_size={rsize}")
    kernel_blob = data[4096:4096 + ksize]
    decompressed = gzip.decompress(kernel_blob) if kernel_blob[:2] == b"\x1f\x8b" else kernel_blob
    if decompressed != expected_raw_kernel:
        sys.exit("ERROR: round-trip kernel mismatch")
    footer = data[-64:]
    if footer[:4] != b"AVBf":
        sys.exit("ERROR: missing AVBf footer")
    _, _, orig_sz, vbmeta_off, vbmeta_sz = struct.unpack_from(">IIQQQ", footer, 4)
    if data[vbmeta_off:vbmeta_off + 4] != b"AVB0":
        sys.exit("ERROR: vbmeta blob missing AVB0 magic")
    print(
        f"  [OK] Round-trip boot_a verify: {len(data)} B, hdr v4, ramdisk=0, "
        f"kernel={ksize} B -> raw={len(decompressed)} B, vbmeta={vbmeta_sz} B @ {vbmeta_off:#x}"
    )


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--target", default="RELEASE", choices=["RELEASE", "DEBUG"])
    ap.add_argument("--stock-boot", type=Path, default=DEFAULT_STOCK_BOOT)
    ap.add_argument("--gzip", action="store_true", help="Gzip-compress Image instead of raw ARM64 Image")
    args = ap.parse_args()

    out_dir = ROOT / "out" / "uefi"
    fd_path = out_dir / f"SILICIUM_UEFI-{args.target}.fd"
    shim_path = out_dir / "BaldurBootShim.bin"
    if not fd_path.is_file():
        sys.exit(f"ERROR: {fd_path} not found. Run scripts/build-uefi.sh first.")
    if not shim_path.is_file():
        sys.exit(f"ERROR: {shim_path} not found. Run scripts/build-uefi.sh first.")
    if not args.stock_boot.is_file():
        sys.exit(f"ERROR: stock boot image not found: {args.stock_boot}")

    print("[*] Verifying SILICIUM_UEFI.fd contents...")
    verify_fd(fd_path, out_dir)

    shim = shim_path.read_bytes()
    fd = fd_path.read_bytes()
    verify_shim(shim, len(fd))

    raw_kernel = shim + fd
    kernel_raw_path = out_dir / f"baldur-uefi-{args.target}.Image"
    kernel_raw_path.write_bytes(raw_kernel)

    if args.gzip:
        kernel_in = out_dir / f"baldur-uefi-{args.target}.Image.gz"
        kernel_in.write_bytes(gzip.compress(raw_kernel, mtime=0))
    else:
        kernel_in = kernel_raw_path
    print(f"  [OK] Kernel payload {kernel_in.name}: {kernel_in.stat().st_size} bytes")

    out_img = out_dir / f"tb323fu-uefi-phase1-2.0.12.088-{args.target}.img"
    print(f"[*] Repacking into stock {args.stock_boot.name} via boot-repack-kernel.py...")
    subprocess.run(
        [sys.executable, str(REPACK_TOOL), str(args.stock_boot), str(kernel_in), str(out_img)],
        check=True,
    )

    verify_repacked_boot(out_img, raw_kernel, args.stock_boot.stat().st_size)
    digest = sha256(out_img)
    print(f"\n[+] Built Phase-1 AVB-preserved boot image: {out_img} ({out_img.stat().st_size} bytes)")
    print(f"    SHA-256: {digest}")


if __name__ == "__main__":
    main()
