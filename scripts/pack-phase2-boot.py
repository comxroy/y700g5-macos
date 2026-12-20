#!/usr/bin/env python3
"""
Lenovo Legion Y700 Gen 5 (TB323FU / baldur) Phase 2 boot image packer.

Takes an arbitrary raw FAT32 image or a UNXNFAT1 chunked-LZMA payload, appends
it behind  [BootShim(EMBEDDED_PAYLOAD_SIZE)] + [SILICIUM_UEFI-phase2.fd], and
wraps the result into the stock ZUXOS 2.0.12.088 boot_a.img through
upstream/tb323fu-linux/tools/boot-repack-kernel.py (Android header v4,
ramdisk_size = 0, stock GKI boot signature + stock vbmeta + AVBf footer,
96 MiB partition ceiling preserved).

boot_a layout (docs/M2-CONTRACT.md section 2.1):

    [BootShim.bin (0x1000, text_offset=0, flags=0xa)]   offset 0
    [SILICIUM_UEFI.fd (0x300000)]                      offset 0x1000
    [payload, 4 KiB aligned]                           offset 0x301000

The BootShim is compiled fresh for the payload: -DEMBEDDED_PAYLOAD_SIZE=<size>
makes its ARM64 Image header image_size = FD_SIZE + payload_size + 0x1000 and
sets x2 = x1 + FD_SIZE / x3 = payload size before it jumps to FD_BASE.

--self-test builds a temporary 4 MiB FAT32 image, runs the whole packing
pipeline and then re-parses the produced boot image to verify the BootShim
image_size, the FD SHA-256, the payload offset and FAT magic, and the AVB
footer / vbmeta blob (the "round trip").
"""
from __future__ import annotations

import argparse
import hashlib
import math
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
REPACK_TOOL = ROOT / "upstream" / "tb323fu-linux" / "tools" / "boot-repack-kernel.py"
DEFAULT_STOCK_BOOT = ROOT / "dumps" / "backup-2.0.12.088" / "boot_a.img"
SHIM_SOURCE = ROOT / "firmware" / "BootShim" / "BootShim.S"
DOCKER_IMAGE = "y700g5-uefi-builder:latest"

FD_SIZE = 0x300000
FD_BASE = 0xC6900000
PAGE = 4096
BOOT_PARTITION_MAX_BYTES = 100_663_296  # 96 MiB exact boot_a / boot_b ceiling
SHIM_LEN = 0x1000                        # BootShim.S: .balign 4096 before _Payload
PAYLOAD_OFFSET = SHIM_LEN + FD_SIZE      # 0x301000

UNXNFAT1_MAGIC = b"UNXNFAT1"
UNXNFAT1_HEADER_SIZE = 24
UNXNFAT1_CHUNK_SIZE = 1024 * 1024


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


# --------------------------------------------------------------------------
# BootShim build
# --------------------------------------------------------------------------

def elf_to_bin(elf: bytes) -> bytes:
    """Extract the allocated sections of an ELF64 little-endian object the
    way `llvm-objcopy -O binary` lays them out (same as upstream
    tb322fc-unixnu-macos tools/build_boot_shim.py)."""
    if elf[:4] != b"\x7fELF" or elf[4] != 2 or elf[5] != 1:
        raise ValueError("expected a little-endian ELF64 object")
    shoff = struct.unpack_from("<Q", elf, 40)[0]
    shentsize = struct.unpack_from("<H", elf, 58)[0]
    shnum = struct.unpack_from("<H", elf, 60)[0]
    if shoff == 0 or shentsize < 64 or shnum == 0:
        raise ValueError("ELF section table is missing")
    headers = [struct.unpack_from("<IIQQQQIIQQ", elf, shoff + i * shentsize) for i in range(shnum)]
    sections = []
    for header in headers:
        _, section_type, flags, address, offset, size = header[:6]
        if section_type == 8 or size == 0 or not (flags & 0x2):  # SHT_NOBITS, SHF_ALLOC
            continue
        sections.append((address, size, elf[offset:offset + size]))
    if not sections:
        raise ValueError("ELF has no allocated sections")
    base = min(s[0] for s in sections)
    end = max(s[0] + s[1] for s in sections)
    out = bytearray(end - base)
    for address, size, data in sections:
        out[address - base:address - base + size] = data
    return bytes(out)


def _compile_shim_native(payload_size: int) -> bytes:
    clang = shutil.which("clang")
    if clang is None:
        raise FileNotFoundError("clang")
    with tempfile.TemporaryDirectory(prefix="baldur-shim-") as tmp:
        obj = Path(tmp) / "BootShim.elf"
        subprocess.run(
            [
                clang, "--target=aarch64-linux-gnu", "-c", str(SHIM_SOURCE), "-o", str(obj),
                "-DFD_BASE=0x%x" % FD_BASE, "-DFD_SIZE=0x%x" % FD_SIZE,
                "-DEMBEDDED_PAYLOAD_SIZE=%d" % payload_size,
            ],
            check=True,
        )
        return elf_to_bin(obj.read_bytes())


def _compile_shim_docker(payload_size: int) -> bytes:
    """Compile BootShim inside the y700g5-uefi-builder container."""
    work = ROOT / "out" / "uefi"
    work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="shim-", dir=work) as tmp:
        rel = Path(tmp).relative_to(ROOT)
        inner = (
            "set -e\n"
            f"clang --target=aarch64-linux-gnu -c /work/{SHIM_SOURCE.relative_to(ROOT)} "
            f"-o /work/{rel}/BootShim.elf -DFD_BASE=0x{FD_BASE:x} -DFD_SIZE=0x{FD_SIZE:x} "
            f"-DEMBEDDED_PAYLOAD_SIZE={payload_size}\n"
            f"llvm-objcopy -O binary /work/{rel}/BootShim.elf /work/{rel}/BootShim.bin\n"
        )
        subprocess.run(
            [
                "docker", "run", "--rm", "-v", f"{ROOT}:/work", "-w", "/work",
                DOCKER_IMAGE, "bash", "-lc", inner,
            ],
            check=True,
        )
        return (Path(tmp) / "BootShim.bin").read_bytes()


def build_bootshim(payload_size: int) -> bytes:
    """Return the 4 KiB BootShim.bin compiled for EMBEDDED_PAYLOAD_SIZE."""
    try:
        image = _compile_shim_native(payload_size)
    except (FileNotFoundError, subprocess.CalledProcessError):
        image = _compile_shim_docker(payload_size)

    if len(image) != SHIM_LEN:
        raise SystemExit(f"ERROR: BootShim length {len(image):#x} != {SHIM_LEN:#x}")
    if image[56:60] != b"ARM\x64":
        raise SystemExit("ERROR: BootShim ARM64 magic missing")
    text_off, img_size, flags = struct.unpack_from("<QQQ", image, 8)
    if text_off != 0 or flags != 0xA:
        raise SystemExit(f"ERROR: BootShim header text_off={text_off:#x} flags={flags:#x}")
    want_size = FD_SIZE + payload_size + SHIM_LEN
    if img_size != want_size:
        raise SystemExit(f"ERROR: BootShim image_size {img_size:#x} != {want_size:#x}")
    return image


# --------------------------------------------------------------------------
# Tiny FAT32 image builder (for --self-test)
# --------------------------------------------------------------------------

def _dirent(name: str, attr: int, cluster: int = 0, size: int = 0) -> bytes:
    raw = name.encode("ascii")
    if len(raw) > 11:
        raise ValueError(name)
    entry = bytearray(32)
    entry[0:11] = raw.ljust(11, b" ")
    entry[11] = attr
    struct.pack_into("<H", entry, 20, (cluster >> 16) & 0xFFFF)
    struct.pack_into("<H", entry, 26, cluster & 0xFFFF)
    struct.pack_into("<I", entry, 28, size)
    return bytes(entry)


def make_fat32_image(path: Path, size: int = 4 * 1024 * 1024) -> None:
    """Write a minimal, self-consistent FAT32 volume of `size` bytes.

    Layout: 32 reserved sectors, 2 FATs, 1 sector per cluster.  Contains
    \\EFI\\UniXNU\\unixnu.toml so the self-test volume looks like a real
    Phase-2 payload.
    """
    sector = 512
    total = size // sector
    reserved = 32
    nfats = 2
    fatsz = 1
    while fatsz * (sector // 4) < total - reserved - nfats * fatsz:
        fatsz += 1
    clusters = total - reserved - nfats * fatsz
    if clusters < 4085 or clusters > 0x0FFFFFF4:
        raise SystemExit(f"ERROR: {size} bytes cannot be a FAT32 volume")

    img = bytearray(size)

    bs = bytearray(sector)
    bs[0:3] = b"\xeb\x58\x90"
    bs[3:11] = b"MSWIN4.1"
    struct.pack_into("<H", bs, 11, sector)
    bs[13] = 1
    struct.pack_into("<H", bs, 14, reserved)
    bs[16] = nfats
    struct.pack_into("<H", bs, 17, 0)
    struct.pack_into("<H", bs, 19, 0)
    bs[21] = 0xF8
    struct.pack_into("<H", bs, 22, 0)
    struct.pack_into("<H", bs, 24, 63)
    struct.pack_into("<H", bs, 26, 255)
    struct.pack_into("<I", bs, 28, 0)
    struct.pack_into("<I", bs, 32, total)
    struct.pack_into("<I", bs, 36, fatsz)
    struct.pack_into("<H", bs, 40, 0)
    struct.pack_into("<H", bs, 42, 0)
    struct.pack_into("<I", bs, 44, 2)     # root cluster
    struct.pack_into("<H", bs, 48, 1)     # FSInfo sector
    struct.pack_into("<H", bs, 50, 6)     # backup boot sector
    bs[64] = 0x80
    bs[66] = 0x29
    struct.pack_into("<I", bs, 67, 0x42414C44)
    bs[71:82] = b"BALDURP2   "
    bs[82:90] = b"FAT32   "
    bs[510:512] = b"\x55\xAA"

    fsinfo = bytearray(sector)
    struct.pack_into("<I", fsinfo, 0, 0x41615252)
    struct.pack_into("<I", fsinfo, 484, 0x61417272)
    struct.pack_into("<I", fsinfo, 488, clusters - 4)
    struct.pack_into("<I", fsinfo, 492, 6)
    struct.pack_into("<I", fsinfo, 508, 0xAA550000)

    fat = bytearray(fatsz * sector)
    struct.pack_into("<I", fat, 0, 0x0FFFFFF8)
    struct.pack_into("<I", fat, 4, 0x0FFFFFFF)

    root, efi, unixnu, toml = 2, 3, 4, 5
    for c in (root, efi, unixnu, toml):
        struct.pack_into("<I", fat, c * 4, 0x0FFFFFFF)

    toml_text = (
        b'version = 1\n[boot]\ntimeout = 3\ndefault = "xnu"\n'
        b'[ui]\ntitle = "BALDUR Phase 2 self-test"\n'
        b'[[entry]]\nid = "xnu"\ntitle = "Boot macOS"\ntype = "xnu"\n'
    )

    root_dir = bytearray(sector)
    root_dir[0:32] = _dirent("BALDURP2   ", 0x08)
    root_dir[32:64] = _dirent("EFI        ", 0x10, efi)
    efi_dir = bytearray(sector)
    efi_dir[0:32] = _dirent(".          ", 0x10, efi)
    efi_dir[32:64] = _dirent("..         ", 0x10, 0)
    efi_dir[64:96] = _dirent("UniXNU     ", 0x10, unixnu)
    unixnu_dir = bytearray(sector)
    unixnu_dir[0:32] = _dirent(".          ", 0x10, unixnu)
    unixnu_dir[32:64] = _dirent("..         ", 0x10, efi)
    unixnu_dir[64:96] = _dirent("unixnu.toml", 0x20, toml, len(toml_text))
    toml_data = bytearray(sector)
    toml_data[:len(toml_text)] = toml_text

    img[0:512] = bs
    img[512:1024] = fsinfo
    img[6 * 512:7 * 512] = bs
    img[7 * 512:8 * 512] = fsinfo
    img[reserved * 512:(reserved + fatsz) * 512] = fat
    img[(reserved + fatsz) * 512:(reserved + 2 * fatsz) * 512] = fat

    data_start = (reserved + nfats * fatsz) * 512
    for index, data in enumerate((root_dir, efi_dir, unixnu_dir, toml_data)):
        off = data_start + index * 512
        img[off:off + 512] = data

    path.write_bytes(img)


# --------------------------------------------------------------------------
# Verification ("round trip")
# --------------------------------------------------------------------------

def verify_fat_payload(payload: bytes) -> None:
    """Accept either a raw FAT32 volume or a UNXNFAT1 chunked-LZMA image."""
    if payload[:8] == UNXNFAT1_MAGIC:
        logical = struct.unpack_from("<Q", payload, 8)[0]
        chunk = struct.unpack_from("<I", payload, 16)[0]
        count = struct.unpack_from("<I", payload, 20)[0]
        if chunk != UNXNFAT1_CHUNK_SIZE or logical == 0 or logical % 512 or \
                count != (logical + UNXNFAT1_CHUNK_SIZE - 1) // UNXNFAT1_CHUNK_SIZE or \
                UNXNFAT1_HEADER_SIZE + count * 8 > len(payload):
            raise SystemExit("ERROR: invalid UNXNFAT1 payload header")
        return
    if len(payload) < 512 or payload[510:512] != b"\x55\xaa":
        raise SystemExit("ERROR: payload is neither FAT32 (55 AA) nor UNXNFAT1")
    if payload[82:90] != b"FAT32   ":
        raise SystemExit("ERROR: payload boot sector is not FAT32")


def verify_roundtrip(out_img: Path, fd_sha: str, payload_sha: str, payload_size: int) -> dict:
    """Re-parse the produced boot_a image from scratch and verify the chain."""
    data = out_img.read_bytes()
    if len(data) != BOOT_PARTITION_MAX_BYTES:
        raise SystemExit(f"ERROR: round-trip: size {len(data)} != {BOOT_PARTITION_MAX_BYTES}")
    if data[:8] != b"ANDROID!":
        raise SystemExit("ERROR: round-trip: missing ANDROID! magic")

    kernel_size, ramdisk_size, _, header_size = struct.unpack_from("<IIII", data, 8)
    header_version = struct.unpack_from("<I", data, 40)[0]
    if header_version != 4 or ramdisk_size != 0:
        raise SystemExit(f"ERROR: round-trip: header v{header_version} ramdisk={ramdisk_size}")

    kernel = data[PAGE:PAGE + kernel_size]
    if kernel[56:60] != b"ARM\x64":
        raise SystemExit("ERROR: round-trip: BootShim ARM64 magic missing")
    text_off, image_size, flags = struct.unpack_from("<QQQ", kernel, 8)
    expected_image_size = FD_SIZE + payload_size + SHIM_LEN
    if text_off != 0 or flags != 0xA or image_size != expected_image_size:
        raise SystemExit(
            f"ERROR: round-trip: shim header text_off={text_off:#x} flags={flags:#x} "
            f"image_size={image_size:#x} (want {expected_image_size:#x})"
        )

    fd = kernel[SHIM_LEN:SHIM_LEN + FD_SIZE]
    if sha256_bytes(fd) != fd_sha:
        raise SystemExit("ERROR: round-trip: FD SHA-256 mismatch")
    if kernel[SHIM_LEN + FD_SIZE:SHIM_LEN + FD_SIZE + 4] == b"\x00" * 4:
        raise SystemExit("ERROR: round-trip: payload offset is zero")

    payload = kernel[PAYLOAD_OFFSET:PAYLOAD_OFFSET + payload_size]
    if sha256_bytes(payload) != payload_sha:
        raise SystemExit("ERROR: round-trip: payload SHA-256 mismatch")
    if payload[:8] == UNXNFAT1_MAGIC:
        magic = "UNXNFAT1"
    elif payload[510:512] == b"\x55\xaa":
        magic = f"FAT32 55AA (FAT32={payload[82:90] == b'FAT32   '})"
    else:
        raise SystemExit("ERROR: round-trip: payload magic not found")

    footer = data[-64:]
    if footer[:4] != b"AVBf":
        raise SystemExit("ERROR: round-trip: missing AVBf footer")
    _, _, original_size, vbmeta_offset, vbmeta_size = struct.unpack_from(">IIQQQ", footer, 4)
    if original_size != vbmeta_offset or data[vbmeta_offset:vbmeta_offset + 4] != b"AVB0":
        raise SystemExit("ERROR: round-trip: vbmeta blob / AVB footer inconsistent")

    return {
        "kernel_size": kernel_size,
        "image_size": image_size,
        "payload_offset": PAYLOAD_OFFSET,
        "payload_magic": magic,
        "vbmeta_offset": vbmeta_offset,
        "vbmeta_size": vbmeta_size,
    }


def run_repack(stock_boot: Path, kernel_path: Path, out_img: Path) -> None:
    subprocess.run(
        [sys.executable, str(REPACK_TOOL), str(stock_boot), str(kernel_path), str(out_img)],
        check=True,
    )


# --------------------------------------------------------------------------
# Main
# --------------------------------------------------------------------------

def read_phase2_fd(target: str) -> Path:
    candidates = [
        ROOT / "out" / "uefi" / f"SILICIUM_UEFI-phase2-{target}.fd",
        ROOT / "out" / "uefi" / f"SILICIUM_UEFI-{target}-phase2.fd",
    ]
    for path in candidates:
        if path.is_file():
            if path.stat().st_size != FD_SIZE:
                raise SystemExit(f"ERROR: {path} size {path.stat().st_size:#x} != {FD_SIZE:#x}")
            return path
    raise SystemExit(
        f"ERROR: Phase-2 FD not found ({candidates[0]}). Run: PHASE=2 ./scripts/build-uefi.sh {target}"
    )


def pack(
    fd_path: Path,
    payload: bytes,
    stock_boot: Path,
    out_img: Path,
    target: str,
) -> dict:
    fd = fd_path.read_bytes()
    if len(fd) != FD_SIZE:
        raise SystemExit(f"ERROR: FD size {len(fd):#x} != {FD_SIZE:#x}")

    if len(payload) % PAGE:
        payload = payload + b"\x00" * (PAGE - len(payload) % PAGE)

    shim = build_bootshim(len(payload))
    raw_kernel = shim + fd + payload

    if len(raw_kernel) + PAGE > BOOT_PARTITION_MAX_BYTES:
        raise SystemExit(
            f"ERROR: BootShim+FD+payload is {len(raw_kernel)} bytes, "
            f"exceeding the 96 MiB boot_a limit ({BOOT_PARTITION_MAX_BYTES})"
        )

    out_dir = ROOT / "out" / "uefi"
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "BaldurBootShim-phase2.bin").write_bytes(shim)
    (out_dir / f"baldur-uefi-phase2-{target}.Image").write_bytes(raw_kernel)

    run_repack(stock_boot, out_dir / f"baldur-uefi-phase2-{target}.Image", out_img)

    info = verify_roundtrip(out_img, sha256_bytes(fd), sha256_bytes(payload), len(payload))
    info.update(
        payload_size=len(payload),
        sha256=sha256_file(out_img),
        out=str(out_img),
    )
    return info


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--target", default="RELEASE", choices=["RELEASE", "DEBUG"])
    ap.add_argument("--payload", type=Path, help="raw FAT32 image or UNXNFAT1 chunked-LZMA payload")
    ap.add_argument("--out", type=Path, help="output boot_a image path")
    ap.add_argument("--stock-boot", type=Path, default=DEFAULT_STOCK_BOOT)
    ap.add_argument("--self-test", action="store_true",
                    help="build a temporary 4 MiB FAT32 payload and verify the full round trip")
    args = ap.parse_args()

    fd_path = read_phase2_fd(args.target)
    fd_sha = sha256_file(fd_path)

    if args.self_test:
        print("[*] Phase-2 self-test: building a temporary 4 MiB FAT32 payload ...")
        with tempfile.TemporaryDirectory(prefix="baldur-p2-selftest-") as tmp:
            payload_path = Path(tmp) / "payload-fat32.img"
            make_fat32_image(payload_path)
            payload = payload_path.read_bytes()
            verify_fat_payload(payload)
            print(f"    payload: {payload_path.name} {len(payload)} B sha256={sha256_bytes(payload)[:16]}...")

            out_img = Path(tmp) / "tb323fu-uefi-phase2-selftest.img"
            info = pack(fd_path, payload, args.stock_boot, out_img, args.target)
            print("[+] self-test round trip OK:")
            print(f"    BootShim image_size = 0x{info['image_size']:x} (FD + payload + 0x1000)")
            print(f"    FD SHA-256         = {fd_sha}")
            print(f"    payload offset     = 0x{info['payload_offset']:x}")
            print(f"    payload magic      = {info['payload_magic']}")
            print(f"    AVB footer         = ok, vbmeta @ 0x{info['vbmeta_offset']:x} ({info['vbmeta_size']} B)")
            print(f"    boot image         = {info['out']} ({BOOT_PARTITION_MAX_BYTES} B) sha256={info['sha256']}")
        return

    if args.payload is None:
        ap.error("--payload is required (or use --self-test)")

    payload = args.payload.read_bytes()
    verify_fat_payload(payload)
    print(f"[*] payload: {args.payload} ({len(payload)} B, sha256={sha256_bytes(payload)[:16]}...)")
    print(f"[*] FD: {fd_path} ({FD_SIZE} B, sha256={fd_sha[:16]}...)")

    out_img = args.out or (ROOT / "out" / "uefi" / f"tb323fu-uefi-phase2-2.0.12.088-{args.target}.img")
    info = pack(fd_path, payload, args.stock_boot, out_img, args.target)

    print(f"[+] Phase-2 boot image: {out_img} ({out_img.stat().st_size} B)")
    print(f"    BootShim image_size = 0x{info['image_size']:x}")
    print(f"    payload offset      = 0x{info['payload_offset']:x}, size {info['payload_size']} B")
    print(f"    payload magic       = {info['payload_magic']}")
    print(f"    AVB footer / vbmeta = ok @ 0x{info['vbmeta_offset']:x}")
    print(f"    SHA-256             = {info['sha256']}")


if __name__ == "__main__":
    main()
