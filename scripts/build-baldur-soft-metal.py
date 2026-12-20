#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build NativeSoftMetal.bundle (arm64e macOS 27.3) for Stage 2 CPU WindowServer desktop."""
from __future__ import annotations

import argparse
import plistlib
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    if sys.platform != "darwin":
        raise SystemExit("build-baldur-soft-metal.py needs macOS: xcrun clang++ and codesign")

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="Output directory for NativeSoftMetal.bundle")
    args = parser.parse_args()

    src_dir = ROOT / "package/BaldurSoftMetal"
    bundle = args.out.resolve() / "NativeSoftMetal.bundle"
    contents = bundle / "Contents"
    macos_dir = contents / "MacOS"
    macos_dir.mkdir(parents=True, exist_ok=True)
    binary = macos_dir / "NativeSoftMetal"

    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    cmd = [
        "xcrun",
        "--sdk", "macosx",
        "clang++",
        "-arch", "arm64e",
        "-mmacosx-version-min=15.0",
        "-isysroot", sdk,
        "-F", str(src_dir / "frameworks"),
        "-bundle",
        "-fobjc-arc",
        "-O2",
        "-Wall",
        "-Wextra",
        str(src_dir / "NativeSoftMetalPlugin.mm"),
        "-framework", "Foundation",
        "-framework", "IOKit",
        "-framework", "Metal",
        "-framework", "IOGPU",
        "-o", str(binary),
    ]
    print("+", " ".join(cmd))
    subprocess.run(cmd, check=True)

    plist = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": "NativeSoftMetal",
        "CFBundleIdentifier": "org.unixnu.baldur.NativeSoftMetal",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "NativeSoftMetal",
        "CFBundlePackageType": "BNDL",
        "CFBundleShortVersionString": "1.0",
        "CFBundleVersion": "1",
        "NSPrincipalClass": "NativeSoftMetalDevice",
    }
    with (contents / "Info.plist").open("wb") as f:
        plistlib.dump(plist, f)

    subprocess.run(
        ["codesign", "--force", "--sign", "-", "--pagesize", "4096", str(bundle)],
        check=True,
    )
    print(f"NativeSoftMetal.bundle built and 4K-signed: {bundle}")


if __name__ == "__main__":
    main()
