#!/usr/bin/env python3
"""
Unpack Qualcomm XBL (xbl.elf / xbl_a.img) using UEFIExtract and parse uefiplat.cfg + DXE inventory.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
UEFIEXTRACT = ROOT / "tools" / "bin" / "uefiextract"


def find_fv_slices(blob: bytes) -> list[int]:
    """Find offsets where an EFI Firmware Volume Header (_FVH at +0x28) starts."""
    hits = []
    pos = 0
    while True:
        idx = blob.find(b"_FVH", pos)
        if idx < 0:
            break
        if idx >= 0x28:
            hits.append(idx - 0x28)
        pos = idx + 4
    return hits


def run_uefiextract(img_path: Path, out_dir: Path) -> Path:
    if not UEFIEXTRACT.exists():
        sys.exit(f"ERROR: {UEFIEXTRACT} not found")
    out_dir.mkdir(parents=True, exist_ok=True)
    work_copy = out_dir / img_path.name
    shutil.copy2(img_path, work_copy)
    cmd = [str(UEFIEXTRACT), str(work_copy), "all"]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode not in (0, 1):
        print(res.stdout)
        print(res.stderr, file=sys.stderr)
    dump_dir = Path(str(work_copy) + ".dump")
    if not dump_dir.exists():
        # Fallback: carve embedded _FVH regions manually and extract each
        raw = img_path.read_bytes()
        offsets = find_fv_slices(raw)
        print(f"Direct UEFIExtract found no dump; carved {len(offsets)} _FVH candidates: {[hex(o) for o in offsets]}")
        for i, off in enumerate(offsets):
            fv_file = out_dir / f"carved_fv_{i}_{off:x}.fv"
            fv_file.write_bytes(raw[off:])
            subprocess.run([str(UEFIEXTRACT), str(fv_file), "all"], capture_output=True, text=True)
        return out_dir
    return dump_dir


def find_uefiplat_cfg(search_root: Path) -> list[Path]:
    hits = []
    for p in search_root.rglob("body.bin"):
        try:
            data = p.read_bytes()
        except OSError:
            continue
        if b"[MemoryMap]" in data and b"[ConfigParameters]" in data:
            hits.append(p)
        elif b"uefiplat.cfg" in data.lower() and len(data) < 64 * 1024:
            hits.append(p)
    return hits


def parse_uefiplat_cfg(text: str) -> dict[str, list[str]]:
    sections: dict[str, list[str]] = {}
    cur = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or line.startswith(";"):
            continue
        m = re.match(r"^\[(.+)\]$", line)
        if m:
            cur = m.group(1).strip()
            sections.setdefault(cur, [])
            continue
        if cur is not None:
            sections[cur].append(line)
    return sections


def list_dxe_names(search_root: Path) -> list[tuple[str, str]]:
    """Collect (UI_name, guid_or_dir) for extracted UEFI modules."""
    mods = []
    for info in search_root.rglob("info.txt"):
        txt = info.read_text(errors="ignore")
        if "Type: File" not in txt:
            continue
        m_name = re.search(r"Text:\s*(.+)", txt)
        m_guid = re.search(r"File GUID:\s*([0-9A-Fa-f-]+)", txt)
        m_sub = re.search(r"Subtype:\s*(.+)", txt)
        name = m_name.group(1).strip() if m_name else ""
        guid = m_guid.group(1).strip() if m_guid else info.parent.name
        sub = m_sub.group(1).strip() if m_sub else ""
        if name or "DXE" in sub or "Driver" in sub:
            mods.append((name or sub, guid))
    return mods


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("xbl_image", type=Path, help="Path to xbl.elf or xbl_a.img")
    ap.add_argument("-o", "--out", type=Path, default=ROOT / "dumps" / "xbl_unpacked")
    args = ap.parse_args()

    if not args.xbl_image.exists():
        sys.exit(f"ERROR: {args.xbl_image} does not exist")

    if args.out.exists():
        shutil.rmtree(args.out)

    print(f"[*] Unpacking {args.xbl_image} -> {args.out}")
    root_dump = run_uefiextract(args.xbl_image, args.out)

    cfgs = find_uefiplat_cfg(args.out)
    print(f"[+] Found {len(cfgs)} uefiplat.cfg candidate(s):")
    for idx, cfg_path in enumerate(cfgs):
        text = cfg_path.read_text(errors="ignore")
        out_cfg = args.out / f"uefiplat_{idx}.cfg"
        out_cfg.write_text(text)
        secs = parse_uefiplat_cfg(text)
        print(f"    - {cfg_path} -> saved {out_cfg} (sections: {list(secs.keys())})")
        for sec_name, lines in secs.items():
            print(f"      [{sec_name}]: {len(lines)} entries")

    mods = list_dxe_names(args.out)
    inv_file = args.out / "dxe_inventory.txt"
    with inv_file.open("w") as f:
        for name, guid in mods:
            f.write(f"{guid}\t{name}\n")
    print(f"[+] Extracted {len(mods)} named/driver FV entries -> {inv_file}")


if __name__ == "__main__":
    main()
