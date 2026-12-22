#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract 26C5035r AppleUSBXHCI vtable ABI from the pinned IPSW kernelcache at build time."""
from __future__ import annotations

import hashlib
import struct
import sys
from pathlib import Path


REQUIRED_SLOTS = {
    "BALDUR_XHCI_SLOT_GET_METACLASS": "12getMetaClassEv",
    "BALDUR_XHCI_SLOT_DEFAULT_POWER": "17defaultPowerStateEv",
    "BALDUR_XHCI_SLOT_REG_READ64": "9regRead64Eyj",
    "BALDUR_XHCI_SLOT_REG_WRITE64": "10regWrite64Eyjy",
}


def find_kernelcache(framework: Path, device: Path, lock: dict) -> Path:
    pinned = lock["ipsw"]["kernelcache_sha256"]
    for pattern in ("kernelcache.decompressed", "*kernelcache*"):
        for candidate in framework.rglob(pattern):
            if candidate.is_file() and candidate.stat().st_size > 20 * 1024 * 1024:
                if hashlib.sha256(candidate.read_bytes()).hexdigest() == pinned:
                    return candidate

    sys.path.insert(0, str(framework / "scripts"))
    from unixnu.cli import parser as ux_parser  # type: ignore
    from unixnu.config import Context  # type: ignore
    from unixnu.ipsw import Ipsw, kernelcache  # type: ignore

    ctx_args = ux_parser().parse_args(
        ["build", "kernel", "-D", str(device), "--os", lock["os_profile"]]
    )
    ctx = Context(ctx_args)
    kc_path = kernelcache(ctx, Ipsw(ctx))
    if hashlib.sha256(kc_path.read_bytes()).hexdigest() != pinned:
        raise SystemExit(f"Kernelcache {kc_path} does not match pinned sha256 {pinned}")
    return kc_path


def emit_xhci_slots(framework: Path, device: Path, lock: dict, out_header: Path) -> None:
    kc_path = find_kernelcache(framework, device, lock)
    sys.path.insert(0, str(framework / "kits/XnuPrelink"))
    import kc_image  # type: ignore

    data = kc_path.read_bytes()
    img = kc_image.Image(data)
    if "com.apple.driver.usb.AppleUSBXHCI" not in img.entries:
        raise SystemExit("com.apple.driver.usb.AppleUSBXHCI missing from kernelcache fileset")

    _, xhci_off = img.entries["com.apple.driver.usb.AppleUSBXHCI"]
    xhci = kc_image.Image(data, xhci_off)

    xhci_syms_by_name: dict[str, int] = {}
    for va, names in xhci.symbols().items():
        for name in names:
            xhci_syms_by_name.setdefault(name, va)

    syms_of_va: dict[int, list[str]] = {}
    ordered_entries = ["com.apple.kernel"] + [e for e in img.entries if e != "com.apple.kernel"]
    for ename in ordered_entries:
        if ename not in img.entries:
            continue
        _, eoff = img.entries[ename]
        eimg = kc_image.Image(data, eoff)
        for va, names in eimg.symbols().items():
            if names:
                bucket = syms_of_va.setdefault(va, [])
                for name in names:
                    if name not in bucket:
                        bucket.append(name)

    for req_sym in (
        "__ZN12AppleUSBXHCI10gMetaClassE",
        "__ZTV12AppleUSBXHCI",
        "__ZN12AppleUSBXHCIC2EPK11OSMetaClass",
        "__ZN12AppleUSBXHCI9MetaClassC2Ev",
    ):
        if req_sym not in xhci_syms_by_name:
            raise SystemExit(f"Missing {req_sym} in com.apple.driver.usb.AppleUSBXHCI")

    meta_va = xhci_syms_by_name["__ZN12AppleUSBXHCI10gMetaClassE"]
    vtable_va = xhci_syms_by_name["__ZTV12AppleUSBXHCI"] + 16
    c2_va = xhci_syms_by_name["__ZN12AppleUSBXHCIC2EPK11OSMetaClass"]
    meta_c2_va = xhci_syms_by_name["__ZN12AppleUSBXHCI9MetaClassC2Ev"]

    # Decode instance size from AppleUSBXHCI::MetaClass::MetaClass(): movz w3, #imm16
    meta_c2_off = img.offset(meta_c2_va, 128)
    inst_size = 0
    for i in range(32):
        (word,) = struct.unpack_from("<I", data, meta_c2_off + 4 * i)
        if (word & 0xFFE0001F) == 0x52800003:
            inst_size = (word >> 5) & 0xFFFF
            break
    if inst_size <= 0:
        raise SystemExit("Failed to decode AppleUSBXHCI instance size from MetaClass::C2")

    fixups = img.fixups()
    divs: list[int] = []
    slot_syms: list[list[str]] = []
    for slot in range(640):
        site = vtable_va + 8 * slot
        entry = fixups.get(site)
        if entry is None:
            break
        target, auth, key, diversity, addr_div = entry
        if not (auth and addr_div and key == 0 and diversity is not None):
            raise SystemExit(
                f"AppleUSBXHCI slot {slot} at {site:#x} has unexpected fixup "
                f"auth={auth} key={key} addr_div={addr_div}"
            )
        divs.append(diversity)
        slot_syms.append(syms_of_va.get(target, [f"+{target:#x}"]))

    if len(divs) < 350:
        raise SystemExit(f"AppleUSBXHCI vtable unexpectedly short: {len(divs)} slots")

    resolved: dict[str, int] = {}
    for macro, suffix in REQUIRED_SLOTS.items():
        matches = [
            idx for idx, names in enumerate(slot_syms)
            if any(s.endswith(suffix) for s in names)
        ]
        if len(matches) != 1:
            raise SystemExit(
                f"Expected 1 slot matching *{suffix} in AppleUSBXHCI, got {matches}: "
                f"{[slot_syms[m] for m in matches]}"
            )
        resolved[macro] = matches[0]

    div_str = ", ".join(f"{d:#06x}" for d in divs)
    lines = [
        "#pragma once",
        "#include <stdint.h>",
        f"#define BALDUR_XHCI_METACLASS_VA {meta_va:#x}ULL",
        f"#define BALDUR_XHCI_VTABLE_VA {vtable_va:#x}ULL",
        f"#define BALDUR_XHCI_C2_VA {c2_va:#x}ULL",
        f"#define BALDUR_XHCI_INSTANCE_SIZE {inst_size:#x}U",
        f"#define BALDUR_XHCI_SLOT_COUNT {len(divs)}U",
    ]
    for macro, idx in resolved.items():
        lines.append(f"#define {macro} {idx}U")
    lines.append(f"static const uint16_t baldur_xhci_slot_diversity[{len(divs)}] = {{ {div_str} }};")
    out_header.parent.mkdir(parents=True, exist_ok=True)
    out_header.write_text("\n".join(lines) + "\n")
    print(
        f"Extracted 26C5035r AppleUSBXHCI ABI: {len(divs)} slots, size={inst_size:#x}, "
        f"getMetaClass={resolved['BALDUR_XHCI_SLOT_GET_METACLASS']}, "
        f"defaultPowerState={resolved['BALDUR_XHCI_SLOT_DEFAULT_POWER']}, "
        f"regRead64={resolved['BALDUR_XHCI_SLOT_REG_READ64']}, "
        f"regWrite64={resolved['BALDUR_XHCI_SLOT_REG_WRITE64']}"
    )
