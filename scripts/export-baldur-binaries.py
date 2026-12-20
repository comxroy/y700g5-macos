#!/usr/bin/env python3
"""
Export extracted Lenovo Y700 Gen 5 (baldur) Qualcomm DXE binaries and raw files
from dumps/uefi_unpacked/ into upstream/Mu-Silicium/Binaries/baldur/ in standard
Project-Silicium EDK2 INF format.
"""
from __future__ import annotations

import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
UNPACKED = ROOT / "dumps" / "uefi_unpacked"
OUT_BIN = ROOT / "upstream" / "Mu-Silicium" / "Binaries" / "baldur"

# Map extracted UI names from baldur uefi.elf -> (subpath_dir, inf_base_name)
# Matches the naming conventions used in Mu-Silicium KaanapaliPkg / infinitiPkg.
DXE_MAP: dict[str, tuple[str, str]] = {
    "EnvDxeEnhanced": ("QcomPkg/Drivers/EnvDxe", "EnvDxeEnhanced"),
    "ShmBridgeDxeLA": ("QcomPkg/Drivers/ShmBridgeDxe", "ShmBridgeDxeLA"),
    "ScmDxeCompat": ("QcomPkg/Drivers/TzDxe", "ScmDxeCompat"),
    "TzDxeLA": ("QcomPkg/Drivers/TzDxe", "TzDxeLA"),
    "ChipInfo": ("QcomPkg/Drivers/ChipInfoDxe", "ChipInfoDxe"),
    "PlatformInfoDxeDriver": ("QcomPkg/Drivers/PlatformInfoDxe", "PlatformInfoDxe"),
    "DALSys": ("QcomPkg/Drivers/DALSYSDxe", "DALSYSDxe"),
    "HALIOMMU": ("QcomPkg/Drivers/HALIOMMUDxe", "HALIOMMUDxe"),
    "HWIODxeDriver": ("QcomPkg/Drivers/HWIODxe", "HWIODxe"),
    "Qup": ("QcomPkg/Drivers/QupDxe", "QupDxe"),
    "GpiDxe": ("QcomPkg/Drivers/GpiDxe", "GpiDxe"),
    "I2C": ("QcomPkg/Drivers/I2CDxe", "I2CDxe"),
    "I3CMaster": ("QcomPkg/Drivers/I3CMasterDxe", "I3CMasterDxe"),
    "SPI": ("QcomPkg/Drivers/SPIDxe", "SPIDxe"),
    "DALTLMM": ("QcomPkg/Drivers/TLMMDxe", "TLMMDxe"),
    "PmicDxe": ("QcomPkg/Drivers/PmicDxe", "PmicDxeLa"),
    "DiskIoDxe": ("MdeModulePkg/Universal/Disk/DiskIoDxe", "DiskIoDxe"),
    "PartitionDxe": ("MdeModulePkg/Universal/Disk/PartitionDxe", "PartitionDxe"),
    "UFSDxe": ("QcomPkg/Drivers/UFSDxe", "UFSDxe"),
    "CmdDbDxe": ("QcomPkg/Drivers/CmdDbDxe", "CmdDbDxe"),
    "PwrUtilsDxe": ("QcomPkg/Drivers/PwrUtilsDxe", "PwrUtilsDxe"),
    "RpmhDxe": ("QcomPkg/Drivers/RpmhDxe", "RpmhDxe"),
    "NpaDxe": ("QcomPkg/Drivers/NpaDxe", "NpaDxe"),
    "ULogDxe": ("QcomPkg/Drivers/ULogDxe", "ULogDxe"),
    "MailboxDxe": ("QcomPkg/Drivers/MailboxDxe", "MailboxDxe"),
    "QcomScmiDxe": ("QcomPkg/Drivers/QcomScmiDxe", "QcomScmiDxe"),
    "VcsDxe": ("QcomPkg/Drivers/VcsDxe", "VcsDxe"),
    "ClockDxe": ("QcomPkg/Drivers/ClockDxe", "ClockDxe"),
    "SPMI": ("QcomPkg/Drivers/SPMIDxe", "SPMIDxe"),
    "ICBDxe": ("QcomPkg/Drivers/ICBDxe", "ICBDxe"),
    "SmemDxe": ("QcomPkg/Drivers/SmemDxe", "SmemDxe"),
    "RscDxe": ("QcomPkg/Drivers/RscDxe", "RscDxe"),
    "CPRDxe": ("QcomPkg/Drivers/CPRDxe", "CPRDxe"),
    "SdccDxe": ("QcomPkg/Drivers/SdccDxe", "SdccDxe"),
    "FeatureEnablerDxe": ("QcomPkg/Drivers/FeatureEnablerDxe", "FeatureEnablerDxe"),
    "DisplayDxe": ("QcomPkg/Drivers/DisplayDxe", "DisplayDxe"),
    "ButtonsDxe": ("QcomPkg/Drivers/ButtonsDxe", "ButtonsDxe"),
    "ChargerExDxe": ("QcomPkg/Drivers/ChargerExDxe", "ChargerExDxe"),
    "IPCCDxe": ("QcomPkg/Drivers/IPCCDxe", "IPCCDxe"),
    "GlinkDxe": ("QcomPkg/Drivers/GLinkDxe", "GLinkDxe"),
    "PmicGlinkDxe": ("QcomPkg/Drivers/PmicGlinkDxe", "PmicGlinkDxe"),
    "QcomChargerDxeLA": ("QcomPkg/Drivers/QcomChargerDxe", "QcomChargerDxeLA"),
    "UsbPwrCtrlDxe": ("QcomPkg/Drivers/UsbPwrCtrlDxe", "UsbPwrCtrlDxe"),
    "TsensDxe": ("QcomPkg/Drivers/TsensDxe", "TsensDxe"),
    "DDRInfoDxe": ("QcomPkg/Drivers/DDRInfoDxe", "DDRInfoDxe"),
    "UsbfnDwc3Dxe": ("QcomPkg/Drivers/UsbfnDwc3Dxe", "UsbfnDwc3Dxe"),
    "XhciPciEmulation": ("QcomPkg/Drivers/XhciPciEmulationDxe", "XhciPciEmulationDxe"),
    "XhciDxe": ("QcomPkg/Drivers/XhciDxe", "XhciDxe"),
    "UsbMsdDxe": ("QcomPkg/Drivers/UsbMsdDxe", "UsbMsdDxe"),
    "UsbDeviceDxe": ("QcomPkg/Drivers/UsbDeviceDxe", "UsbDeviceDxe"),
    "UsbConfigDxe": ("QcomPkg/Drivers/UsbConfigDxe", "UsbConfigDxe"),
    "UsbInitDxe": ("QcomPkg/Drivers/UsbInitDxe", "UsbInitDxe"),
    "UCDxe": ("QcomPkg/Drivers/UCDxe", "UCDxe"),
    "RngDxe": ("QcomPkg/Drivers/RNGDxe", "RngDxe"),
    "PILDxe": ("QcomPkg/Drivers/PILDxe", "PILDxe"),
    "PILProxyDxe": ("QcomPkg/Drivers/PILProxyDxe", "PILProxyDxe"),
    "SPSSDxe": ("QcomPkg/Drivers/SPSSDxe", "SPSSDxe"),
    "BoardIdDxe": ("QcomPkg/Drivers/BoardIdDxe", "BoardIdDxe"),
    "PsStateDxe": ("QcomPkg/Drivers/PsStateDxe", "PsStateDxe"),
}

RAW_FILES = [
    "SecParti.cfg",
    "uefipil.cfg",
    "Panel_baldur_nt36523_csot_3k_dsc_video_panel.xml",
    "PanelSimConfig.csv",
]


def find_fv_entries(root: Path) -> dict[str, tuple[str, Path]]:
    """Map UI text -> (FILE_GUID, entry_dir)."""
    found: dict[str, tuple[str, Path]] = {}
    for info in root.rglob("info.txt"):
        txt = info.read_text(errors="ignore")
        if "Type: File" not in txt:
            continue
        m_name = re.search(r"Text:\s*(.+)", txt)
        m_guid = re.search(r"File GUID:\s*([0-9A-Fa-f-]+)", txt)
        if not (m_name and m_guid):
            continue
        name = m_name.group(1).strip()
        guid = m_guid.group(1).strip().upper()
        # Prefer the entry containing a PE32 or Raw section
        entry_dir = info.parent
        if name not in found or any("PE32" in d.name for d in entry_dir.iterdir() if d.is_dir()):
            found[name] = (guid, entry_dir)
    return found


def write_binary_inf(dest_dir: Path, base_name: str, guid: str, has_depex: bool) -> None:
    lines = [
        "[Defines]",
        "  INF_VERSION                    = 0x0001001B",
        f"  BASE_NAME                      = {base_name}",
        f"  FILE_GUID                      = {guid}",
        "  MODULE_TYPE                    = DXE_DRIVER",
        "  VERSION_STRING                 = 1.0",
        "",
        "[Binaries.AARCH64]",
        f"  PE32|{base_name}.efi|*",
    ]
    if has_depex:
        lines.append(f"  DXE_DEPEX|{base_name}.depex|*")
    lines.append("")
    (dest_dir / f"{base_name}.inf").write_text("\n".join(lines), encoding="utf-8")


def main() -> None:
    if not UNPACKED.exists():
        sys.exit(f"ERROR: {UNPACKED} does not exist. Run unpack-xbl.py first.")

    if OUT_BIN.exists():
        shutil.rmtree(OUT_BIN)
    OUT_BIN.mkdir(parents=True, exist_ok=True)

    entries = find_fv_entries(UNPACKED)
    exported = 0
    missing = []

    for ui_name, (rel_dir, base_name) in DXE_MAP.items():
        if ui_name not in entries:
            missing.append(ui_name)
            continue
        guid, entry_dir = entries[ui_name]
        pe32_dir = next((d for d in entry_dir.iterdir() if d.is_dir() and "PE32 image section" in d.name), None)
        if not pe32_dir or not (pe32_dir / "body.bin").is_file():
            missing.append(f"{ui_name} (no PE32)")
            continue
        depex_dir = next((d for d in entry_dir.iterdir() if d.is_dir() and "DXE dependency section" in d.name), None)

        dest_dir = OUT_BIN / rel_dir
        dest_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(pe32_dir / "body.bin", dest_dir / f"{base_name}.efi")
        has_depex = False
        if depex_dir and (depex_dir / "body.bin").is_file():
            shutil.copy2(depex_dir / "body.bin", dest_dir / f"{base_name}.depex")
            has_depex = True
        write_binary_inf(dest_dir, base_name, guid, has_depex)
        exported += 1

    raw_out = OUT_BIN / "RawFiles"
    raw_out.mkdir(parents=True, exist_ok=True)
    raw_meta = []
    for raw_name in RAW_FILES:
        if raw_name not in entries:
            print(f"[WARN] raw file missing: {raw_name}")
            continue
        guid, entry_dir = entries[raw_name]
        raw_sec = next((d for d in entry_dir.iterdir() if d.is_dir() and "Raw section" in d.name), None)
        if raw_sec and (raw_sec / "body.bin").is_file():
            shutil.copy2(raw_sec / "body.bin", raw_out / raw_name)
            raw_meta.append((guid, raw_name))

    print(f"[+] Exported {exported}/{len(DXE_MAP)} DXE drivers to {OUT_BIN}")
    if missing:
        print(f"[WARN] Missing DXEs ({len(missing)}): {missing}")
    print(f"[+] Exported {len(raw_meta)} RawFiles:")
    for guid, name in raw_meta:
        print(f"    {guid}  {name}")


if __name__ == "__main__":
    main()
