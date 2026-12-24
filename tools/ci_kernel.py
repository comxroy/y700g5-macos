#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cloud build orchestrator for the baldur (TB323FU) macOS 27.3 arm64e kernel.

Stages:
  configure  sync the defconfig and device scripts into the UniXNU tree
  native     build the native arm64e kernel plus the libBaldur*.a archives
  prelink    native + prelink against the macOS 27.3 kernelcache and write
             kernel.macho.lzma

All paths are derived from board.toml / upstream.lock.json; nothing here is a
machine-specific absolute path.  Run from a GitHub Actions macos-26 runner
with a checked-out UniXNU at .work/UniXNU.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import lzma
import os
import shutil
import struct
import subprocess
from pathlib import Path

try:  # Python 3.11+
    import tomllib
except ModuleNotFoundError:  # pragma: no cover - Python < 3.11
    import tomli as tomllib  # type: ignore

ROOT = Path(__file__).resolve().parents[1]
WORK_UX = ROOT / ".work/UniXNU"
BOARD_TOML = ROOT / "board.toml"
LOCK_PATH = ROOT / "upstream.lock.json"

XNU_OBJ_REL = Path("build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837")
NATIVE_KERNEL_NAME = "mach.development.bcm2837.unstripped.noctf"
LINKER_ARTIFACTS = (
    "mach.development.bcm2837",
    "mach.development.bcm2837.unstripped",
    "mach.development.bcm2837.unstripped.noctf",
)
BALDUR_ARCHIVES = (
    "build/baldur-armcpu/libBaldurArmCpu.a",
    "build/baldur-early-console/libBaldurEarlyConsole.a",
    "build/baldur-usb-cdc/libBaldurUsbCdc.a",
)


def run(cmd: list, *, cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, check=True)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def load_board() -> dict:
    """Static facts from board.toml: [board] name, os_profile and defconfig."""
    if not BOARD_TOML.is_file():
        raise SystemExit(f"Missing {BOARD_TOML}; this is the baldur device repository.")
    data = tomllib.loads(BOARD_TOML.read_text(encoding="utf-8"))
    board = data.get("board", {})
    name = board.get("name")
    os_profile = board.get("os_profile")
    defconfig = data.get("kernel", {}).get("defconfig")
    if not name or not os_profile or not defconfig:
        raise SystemExit("board.toml needs [board] name, os_profile and [kernel] defconfig")
    return {"name": name, "os_profile": os_profile, "defconfig": defconfig}


def load_lock() -> dict:
    if not LOCK_PATH.is_file():
        raise SystemExit(f"Missing {LOCK_PATH}")
    return json.loads(LOCK_PATH.read_text())


def unixnu_commit(lock: dict) -> str | None:
    entry = lock.get("unixnu")
    if isinstance(entry, dict):
        return entry.get("commit")
    return lock.get("unixnu_commit")


def work_dir() -> Path:
    """out/<board>/<os_profile>/<defconfig-without-suffix> (UniXNU schema v2)."""
    board = load_board()
    config = board["defconfig"]
    if config.endswith("_defconfig"):
        config = config[: -len("_defconfig")]
    return WORK_UX / "out" / board["name"] / board["os_profile"] / config


def tree_dir() -> Path:
    return work_dir() / "tree"


def verify_lock() -> None:
    if not (WORK_UX / "unixnu").is_file():
        raise SystemExit(f"Missing UniXNU checkout at {WORK_UX}")
    wanted = unixnu_commit(load_lock())
    if not wanted:
        raise SystemExit("upstream.lock.json has no unixnu commit")
    head = subprocess.check_output(["git", "-C", str(WORK_UX), "rev-parse", "HEAD"], text=True).strip()
    if head != wanted:
        raise SystemExit(f"UniXNU HEAD {head} != pinned {wanted}")


def _clang_supports_flag(flag: str) -> bool:
    """Probe whether both PATH clang++ and xcrun clang++ accept a warning flag."""
    for cmd in (["clang++"], ["xcrun", "clang++"]):
        try:
            r = subprocess.run(
                cmd + ["-fsyntax-only", "-Werror", flag, "-x", "c++", "/dev/null"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            if r.returncode != 0:
                return False
        except FileNotFoundError:
            continue
    return True


def _apply_clang_warning_compat() -> None:
    """Strip Clang-20-only -Wno-unnecessary-virtual-specifier on Xcode 26.3 / LLVM 19 runners."""
    flag = "-Wno-unnecessary-virtual-specifier"
    if _clang_supports_flag(flag):
        return
    print(f"ci_kernel: host clang rejects {flag}; patching ephemeral scripts -> -Wno-unknown-warning-option", flush=True)
    dirs = [WORK_UX / "scripts"]
    board = load_board()
    for tree in WORK_UX.glob(f"out/{board['name']}/*/*/tree"):
        if (tree / "scripts").is_dir():
            dirs.append(tree / "scripts")
    patched = 0
    for d in dirs:
        if not d.is_dir():
            continue
        for p in sorted(d.glob("*.py")):
            if p.is_symlink() or not p.is_file():
                continue
            text = p.read_text(encoding="utf-8", errors="ignore")
            if flag in text:
                p.write_text(text.replace(flag, "-Wno-unknown-warning-option"), encoding="utf-8")
                patched += 1
    print(f"ci_kernel: patched {patched} script(s) for compiler warning compatibility", flush=True)


def sync_device_scripts() -> None:
    """Refresh this repository's scripts into every cached build tree."""
    board = load_board()
    for tree in WORK_UX.glob(f"out/{board['name']}/*/*/tree"):
        dst = tree / "scripts"
        if not dst.is_dir():
            continue
        for src in (ROOT / "scripts").iterdir():
            if src.is_file():
                shutil.copy2(src, dst / src.name)
    _apply_clang_warning_compat()


def configure() -> None:
    verify_lock()
    board = load_board()
    run(
        ["./unixnu", "defconfig", board["defconfig"], "-D", str(ROOT), "--os", board["os_profile"]],
        cwd=WORK_UX,
    )
    sync_device_scripts()


def _check_no_fixup_imports(kernel: Path) -> None:
    """A native (un-prelinked) kernel must have zero chained-fixup imports."""
    raw = kernel.read_bytes()
    ncmds = struct.unpack_from("<I", raw, 16)[0]
    off = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", raw, off)
        if cmd == 0x80000034:  # LC_DYLD_CHAINED_FIXUPS
            dataoff = struct.unpack_from("<I", raw, off + 8)[0]
            _, _, imports_off, syms_off, imports_cnt, imports_fmt, _ = struct.unpack_from("<7I", raw, dataoff)
            if imports_cnt:
                names = []
                for idx in range(min(imports_cnt, 32)):
                    if imports_fmt == 1:
                        word = struct.unpack_from("<I", raw, dataoff + imports_off + idx * 4)[0]
                        name_off = (word >> 9) & 0x7FFFFF
                    else:
                        name_off = 0
                    s = raw[dataoff + syms_off + name_off :].split(b"\0", 1)[0].decode("utf-8", errors="ignore")
                    names.append(s)
                raise SystemExit(f"Native kernel has {imports_cnt} chained fixup imports: {names}")
        off += size


def build_native() -> Path:
    configure()
    board = load_board()
    env = dict(os.environ, UNIXNU_DEVICE=str(ROOT))
    run(["./unixnu", "fetch", "-D", str(ROOT), "--os", board["os_profile"]], cwd=WORK_UX, env=env)
    run(
        ["./unixnu", "build", "kernel", "-D", str(ROOT), "--os", board["os_profile"], "--skip-prelink"],
        cwd=WORK_UX,
        env=env,
    )
    kernel = tree_dir() / XNU_OBJ_REL / NATIVE_KERNEL_NAME
    if not kernel.is_file():
        raise SystemExit(f"Native kernel missing: {kernel}")
    _check_no_fixup_imports(kernel)
    for rel in BALDUR_ARCHIVES:
        archive = tree_dir() / rel
        if not archive.is_file():
            raise SystemExit(f"Baldur driver archive missing after build: {archive}")
        print(f"archive: {rel} ({archive.stat().st_size} bytes)")
    print(
        f"Native kernel built: {kernel} ({kernel.stat().st_size} bytes, 0 fixup imports, "
        f"sha256={sha256_file(kernel)[:16]}...)"
    )
    return kernel


def build_prelink() -> tuple[Path, Path]:
    build_native()
    board = load_board()
    env = dict(os.environ, UNIXNU_DEVICE=str(ROOT))
    run(["./unixnu", "build", "prelink", "-D", str(ROOT), "--os", board["os_profile"]], cwd=WORK_UX, env=env)

    out_dir = work_dir()
    matches = sorted(out_dir.rglob("kernel.macho"))
    if not matches:
        raise SystemExit(f"Prelinked kernel.macho not found under {out_dir}")
    kernel_macho = matches[0]
    lzma_path = kernel_macho.with_suffix(".macho.lzma")
    raw = kernel_macho.read_bytes()
    compressed = bytearray(lzma.compress(raw, format=lzma.FORMAT_ALONE, preset=6))
    # EDK2 LzmaUefiDecompressGetInfo rejects unknown size (0xFFFFFFFFFFFFFFFF);
    # write the exact 8-byte little-endian uncompressed size into LZMA header [5:13].
    compressed[5:13] = len(raw).to_bytes(8, "little")
    lzma_path.write_bytes(bytes(compressed))
    print(
        f"Prelinked kernel: {kernel_macho} ({len(raw)} B) -> LZMA ({len(compressed)} B, "
        f"sha256={sha256_file(lzma_path)[:16]}...)"
    )
    return kernel_macho, lzma_path


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("configure", "native", "prelink"))
    ns = parser.parse_args()
    if ns.stage == "configure":
        configure()
    elif ns.stage == "native":
        build_native()
    elif ns.stage == "prelink":
        build_prelink()


if __name__ == "__main__":
    main()
