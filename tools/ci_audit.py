#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Clean-room and configuration audit for the baldur (TB323FU) M2 repository.

Checks, all offline:
  1. no forbidden binary blobs (.efi/.fd/.img/.ipsw/.dth/.macho/...) in the
     source tree, no private keys or access tokens, no device serial numbers;
  2. every TOML parses, every GitHub Actions workflow parses as YAML;
  3. every Python file in scripts/, tools/ and package/** compiles;
  4. dts/baldur.dts compiles with dtc when dtc is installed;
  5. references are self-consistent: board.toml [kernel].archives scripts
     exist, defconfig exists and names the three Baldur archives, feeds.toml
     local sources exist, patch series entries exist, workflows only invoke
     existing tools, and SM8750 (0x16000000) is gone from the baldur files.

`--skip-ds2` tolerates the DS-2 owned files (board.toml, feeds.toml,
hardware.toml, upstream.lock.json, soc/, dts/, configs/, patches/) not being
in place yet; checks that can run on the files that do exist still run.
"""
from __future__ import annotations

import argparse
import py_compile
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

try:  # Python 3.11+
    import tomllib
except ModuleNotFoundError:  # pragma: no cover
    import tomli as tomllib  # type: ignore

ROOT = Path(__file__).resolve().parents[1]

SKIP_TOP = {".git", ".work", "out", ".cache", "dumps", "upstream", "build", "node_modules", ".venv"}
SKIP_PARTS = {"__pycache__", ".mypy_cache", ".pytest_cache"}

FORBIDDEN_EXTS = {
    ".efi", ".fd", ".img", ".dmg", ".ipsw", ".dbr", ".macho", ".age", ".bin",
    ".key", ".dtb", ".elf", ".mbn", ".fw", ".p12", ".pfx", ".jks", ".keystore",
}

SECRET_PATTERNS = [
    re.compile(r"AGE-SECRET-KEY-1[0-9A-Z]+"),
    re.compile(r"ghp_[A-Za-z0-9]{20,}"),
    re.compile(r"gho_[A-Za-z0-9]{20,}"),
    re.compile(r"github_pat_[A-Za-z0-9_]{20,}"),
    re.compile(r"AKIA[0-9A-Z]{16}"),
    re.compile(r"-----BEGIN (RSA |EC |DSA |OPENSSH )?PRIVATE KEY-----"),
]

SERIAL_PATTERNS = [
    re.compile(r"(?i)\b(?:ro\.serialno|serial[_ ]?number|serial[_ ]?no|device[_ ]serial)\s*[:=]"),
    re.compile(r"(?i)\b(?:fastboot|adb)\s+(?:-s|--serial)\s+\S+"),
    re.compile(r"(?i)\b(?:S/N|SN)\s*[:=]\s*[A-Za-z0-9]{6,}"),
]

DS2_FILES = [
    "board.toml",
    "feeds.toml",
    "hardware.toml",
    "upstream.lock.json",
    "dts/baldur.dts",
    "configs/baldur_macos_defconfig",
]
DS2_DIRS = ["soc/sm8850"]

DS3_REQUIRED = [
    "package/BaldurArmCpu/ArmCpu.cpp",
    "package/BaldurArmCpu/ArmCpuSleep.h",
    "package/BaldurEarlyConsole/baldur_early_console.c",
    "package/BaldurEarlyConsole/baldur_early_console.h",
    "package/BaldurUsbCdc/baldur_usb_cdc.c",
    "package/BaldurUsbCdc/Dwc3.c",
    "scripts/build-baldur-armcpu.py",
    "scripts/build-baldur-early-console.py",
    "scripts/build-baldur-usb-cdc.py",
    "tools/ci_kernel.py",
    "tools/ci_cache.py",
    "tools/ci_audit.py",
    "tools/baldur_bootargs.py",
    ".github/workflows/checks.yml",
    ".github/workflows/uefi.yml",
    ".github/workflows/macos-kernel.yml",
]

BALDUR_ARCHIVE_SCRIPTS = (
    "build-baldur-armcpu.py",
    "build-baldur-early-console.py",
    "build-baldur-usb-cdc.py",
)


def walk_source(root: Path):
    for p in sorted(root.rglob("*")):
        if p.is_dir() or p.is_symlink():
            continue
        rel = p.relative_to(root)
        if rel.parts[0] in SKIP_TOP:
            continue
        if any(part in SKIP_PARTS for part in rel.parts):
            continue
        if len(rel.parts) > 1 and rel.parts[0] == "firmware" and rel.parts[1] == "vendor":
            continue
        yield p, rel


# --------------------------------------------------------------------------
# 1. clean-room: binaries, secrets, serial numbers
# --------------------------------------------------------------------------

def check_clean_room(root: Path, errors: list[str]) -> None:
    scanned = 0
    for p, rel in walk_source(root):
        scanned += 1
        if p.suffix.lower() in FORBIDDEN_EXTS:
            errors.append(f"Forbidden binary file in source tree: {rel}")
            continue
        try:
            size = p.stat().st_size
        except OSError:
            continue
        if size > 2 * 1024 * 1024:
            continue
        try:
            data = p.read_bytes()
        except OSError:
            continue
        if b"\0" in data[:4096]:
            continue  # binary without a forbidden extension (e.g. tools/bin/uefiextract)
        text = data.decode("utf-8", errors="ignore")
        for pat in SECRET_PATTERNS:
            m = pat.search(text)
            if m:
                errors.append(f"Potential secret ({pat.pattern[:32]}...) in {rel}")
        for pat in SERIAL_PATTERNS:
            m = pat.search(text)
            if m:
                errors.append(f"Potential device serial number pattern in {rel}: {m.group(0)[:64]!r}")
    gitignore = root / ".gitignore"
    if gitignore.is_file():
        text = gitignore.read_text(encoding="utf-8")
        for needed in ("dumps/", "upstream/", "out/"):
            if needed not in text:
                errors.append(f".gitignore does not exclude {needed}")
    print(f"clean-room: scanned {scanned} source files")


# --------------------------------------------------------------------------
# 2/3. syntax: TOML, YAML, Python
# --------------------------------------------------------------------------

def check_toml(root: Path, skip_ds2: bool, errors: list[str]) -> None:
    files = [root / "board.toml", root / "feeds.toml", root / "hardware.toml"]
    files += sorted((root / "soc").rglob("*.toml")) if (root / "soc").is_dir() else []
    seen = 0
    for path in files:
        if not path.is_file():
            if skip_ds2 and (path.name in ("board.toml", "feeds.toml", "hardware.toml")):
                print(f"toml: skipped missing DS-2 file {path.relative_to(root)}")
                continue
            errors.append(f"Missing TOML file: {path.relative_to(root)}")
            continue
        try:
            tomllib.loads(path.read_text(encoding="utf-8"))
            seen += 1
        except Exception as exc:  # tomllib.TOMLDecodeError, UnicodeDecodeError
            errors.append(f"{path.relative_to(root)} invalid TOML: {exc}")
    print(f"toml: parsed {seen} files")


def _yaml_strings(node) -> list[str]:
    out: list[str] = []
    if isinstance(node, str):
        out.append(node)
    elif isinstance(node, dict):
        for k, v in node.items():
            out.extend(_yaml_strings(k))
            out.extend(_yaml_strings(v))
    elif isinstance(node, list):
        for v in node:
            out.extend(_yaml_strings(v))
    return out


def check_yaml(root: Path, errors: list[str]) -> None:
    wf_dir = root / ".github/workflows"
    if not wf_dir.is_dir():
        errors.append("Missing .github/workflows directory")
        return
    files = sorted(wf_dir.glob("*.yml")) + sorted(wf_dir.glob("*.yaml"))
    if not files:
        errors.append("No workflow files in .github/workflows")
        return
    try:
        import yaml  # type: ignore
    except Exception:
        yaml = None
    for path in files:
        text = path.read_text(encoding="utf-8")
        if yaml is not None:
            try:
                docs = list(yaml.safe_load_all(text))
            except Exception as exc:
                errors.append(f"{path.relative_to(root)} invalid YAML: {exc}")
                continue
            if not docs or docs[0] is None:
                errors.append(f"{path.relative_to(root)} is empty")
                continue
            blob = "\n".join(_yaml_strings(docs))
        else:
            blob = text
            if "\t" in text:
                errors.append(f"{path.relative_to(root)} contains a tab (invalid YAML indentation)")
        # Every `python3 tools/...` / `bash scripts/...` invocation must exist.
        for m in re.finditer(r"(?:python3|bash)\s+((?:tools|scripts)/[A-Za-z0-9_./-]+\.(?:py|sh))", blob):
            target = root / m.group(1)
            if not target.is_file():
                errors.append(f"{path.relative_to(root)} references missing file {m.group(1)}")
    if yaml is None:
        print("yaml: PyYAML unavailable; only tab/indent and reference checks ran")
    else:
        print(f"yaml: parsed {len(files)} workflow files")


def check_python(root: Path, errors: list[str]) -> None:
    files = []
    for directory in ("scripts", "tools"):
        d = root / directory
        if d.is_dir():
            files += [p for p in sorted(d.rglob("*.py")) if "__pycache__" not in p.parts]
    pkg = root / "package"
    if pkg.is_dir():
        files += [p for p in sorted(pkg.rglob("*.py")) if "__pycache__" not in p.parts]
    with tempfile.TemporaryDirectory(prefix="baldur-pyc-") as tmp:
        for index, path in enumerate(files):
            try:
                py_compile.compile(str(path), cfile=str(Path(tmp) / f"{index}.pyc"), doraise=True)
            except py_compile.PyCompileError as exc:
                errors.append(f"Python syntax error: {exc}")
    print(f"python: compiled {len(files)} files")


# --------------------------------------------------------------------------
# 4. DTS
# --------------------------------------------------------------------------

def check_dts(root: Path, skip_ds2: bool, errors: list[str]) -> None:
    dts = root / "dts/baldur.dts"
    if not dts.is_file():
        if skip_ds2:
            print("dts: skipped missing DS-2 file dts/baldur.dts")
            return
        errors.append("Missing dts/baldur.dts")
        return
    dtc = shutil.which("dtc")
    if dtc is None:
        print("dtc not installed; skipped DTS compile check")
        return
    with tempfile.TemporaryDirectory(prefix="baldur-dtc-") as tmp:
        out = Path(tmp) / "baldur.dtb"
        cmd = [dtc, "-I", "dts", "-O", "dtb", "-o", str(out), str(dts)]
        for inc in sorted(root.glob("soc/*/dts")):
            cmd[1:1] = ["-i", str(inc)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            errors.append(f"dtc failed for dts/baldur.dts: {res.stderr[-2000:]}")
        else:
            print(f"dtc OK: dts/baldur.dts ({out.stat().st_size} bytes)")


# --------------------------------------------------------------------------
# 5. reference consistency
# --------------------------------------------------------------------------

def _local_path_ok(root: Path, spec: str) -> bool:
    """Resolve a board.toml path with an optional device:/soc:/arch: prefix."""
    if ":" in spec:
        kind, _, rest = spec.partition(":")
        if kind == "device":
            return (root / rest).exists()
        if kind == "soc":
            return any((root / "soc").glob(f"*/{rest}")) if (root / "soc").is_dir() else False
        if kind == "arch":
            return True  # UniXNU arch profile, not in this repository
    return (root / spec).exists()


def check_references(root: Path, skip_ds2: bool, errors: list[str]) -> None:
    board = root / "board.toml"
    if not board.is_file():
        if skip_ds2:
            print("references: skipped (board.toml not present yet)")
        else:
            errors.append("Missing board.toml")
    else:
        try:
            data = tomllib.loads(board.read_text(encoding="utf-8"))
        except Exception as exc:
            errors.append(f"board.toml invalid: {exc}")
            data = {}
        if data:
            kernel = data.get("kernel", {})
            defconfig = kernel.get("defconfig")
            if defconfig and not (root / "configs" / defconfig).is_file():
                if not skip_ds2:
                    errors.append(f"board.toml defconfig missing: configs/{defconfig}")
            archives = kernel.get("archives", [])
            if not isinstance(archives, list):
                errors.append("board.toml [kernel].archives must be a list")
                archives = []
            scripts = set()
            for entry in archives:
                if not isinstance(entry, str):
                    continue
                token = entry.split()[0] if entry.split() else ""
                if token.endswith(".py") or token.endswith(".sh"):
                    scripts.add(Path(token).name)
                    candidate = root / token if token.startswith(("scripts/", "tools/")) else root / "scripts" / token
                    # build-corecrypto-14.py and friends come from the UniXNU
                    # framework tree; only the baldur-owned commands must
                    # exist in this repository's scripts/.
                    if not candidate.is_file() and (token.startswith("build-baldur-") or "/" in token):
                        errors.append(f"board.toml archive script missing: {token}")
            for needed in BALDUR_ARCHIVE_SCRIPTS:
                if needed not in scripts:
                    errors.append(f"board.toml [kernel].archives does not list {needed}")
            entry_tokens = [e.split()[0] for e in archives if isinstance(e, str) and e.split()]
            if "build-baldur-armcpu.py" in entry_tokens and "component:ArmCpu" in entry_tokens:
                if entry_tokens.index("build-baldur-armcpu.py") < entry_tokens.index("component:ArmCpu"):
                    errors.append(
                        "board.toml [kernel].archives: build-baldur-armcpu.py must come after "
                        "component:ArmCpu (it replaces build/armcpu/libArmCpu.a)"
                    )
            dt = data.get("device_tree", {})
            if dt.get("source") and not _local_path_ok(root, dt["source"]):
                errors.append(f"board.toml device_tree.source missing: {dt['source']}")
            for inc in dt.get("include_dirs", []) or []:
                if not _local_path_ok(root, inc):
                    errors.append(f"board.toml device_tree.include_dirs missing: {inc}")
            hw = (data.get("board") or {}).get("hardware") or data.get("hardware") or {}
            expect_hw = {
                "gic_distributor": "0x17000000",
                "gic_redistributors": "0x17080000",
                "gic_redistributor_stride": "0x40000",
                "framebuffer_base": "0xfc800000",
                "framebuffer_width": 1904,
                "framebuffer_height": 3040,
                "framebuffer_stride": 7616,
            }
            for key, want in expect_hw.items():
                if key in hw and str(hw[key]).lower() != str(want).lower():
                    errors.append(f"board.toml board.hardware.{key}={hw[key]!r} != {want!r}")
            text = board.read_text(encoding="utf-8")
            if "0x16000000" in text:
                errors.append("board.toml still contains SM8750 GIC 0x16000000")
            if "sm8750" in text.lower():
                errors.append("board.toml still mentions sm8750")

    cfg = root / "configs/baldur_macos_defconfig"
    if cfg.is_file():
        text = cfg.read_text(encoding="utf-8")
        for flag in ("-DXNU_BALDUR_EARLY_CONSOLE=1", "-DXNU_BALDUR_USB_CDC=1"):
            if flag not in text:
                errors.append(f"configs/baldur_macos_defconfig missing {flag}")
        for archive in ("libBaldurEarlyConsole.a", "libBaldurUsbCdc.a"):
            if archive not in text:
                errors.append(f"configs/baldur_macos_defconfig does not link {archive}")
        # XNU_ARMCPU=1 force_loads build/armcpu/libArmCpu.a: the ArmCpu archive
        # is installed there in place (not via CONFIG_XNU_EXTRA_LD_ARCHIVES).
        if "libBaldurArmCpu.a" not in text:
            arm_script = root / "scripts/build-baldur-armcpu.py"
            if not arm_script.is_file() or "build/armcpu" not in arm_script.read_text(encoding="utf-8"):
                errors.append(
                    "libBaldurArmCpu.a is not linked: no defconfig entry and "
                    "build-baldur-armcpu.py does not install build/armcpu/libArmCpu.a"
                )
    elif not skip_ds2:
        errors.append("Missing configs/baldur_macos_defconfig")

    bootargs = root / "tools/baldur_bootargs.py"
    if board.is_file() and bootargs.is_file():
        result = subprocess.run([sys.executable, str(bootargs), "--check"],
                                capture_output=True, text=True)
        if result.returncode != 0:
            errors.append("baldur_bootargs.py --check failed: " + (result.stdout + result.stderr).strip())
        else:
            print(result.stdout.strip())

    feeds = root / "feeds.toml"
    if feeds.is_file():
        try:
            data = tomllib.loads(feeds.read_text(encoding="utf-8"))
            sources = data.get("source", []) or []
            for src in sources:
                local = src.get("local") if isinstance(src, dict) else None
                if local and not (root / local).exists():
                    errors.append(f"feeds.toml local source missing: {local}")
        except Exception as exc:
            errors.append(f"feeds.toml invalid: {exc}")
    elif not skip_ds2:
        errors.append("Missing feeds.toml")

    for series in ("patches/pre-os/series", "patches/xnu/core/series", "patches/xnu/series"):
        path = root / series
        if not path.is_file():
            if not skip_ds2 and series != "patches/xnu/series":
                errors.append(f"Missing patch series: {series}")
            continue
        for raw in path.read_text(encoding="utf-8").splitlines():
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if not (path.parent / line).is_file():
                errors.append(f"Missing patch listed in {series}: {line}")

    if not skip_ds2:
        for d in DS2_DIRS:
            if not (root / d).is_dir():
                errors.append(f"Missing DS-2 directory: {d}")
        for f in DS2_FILES:
            if not (root / f).is_file():
                errors.append(f"Missing DS-2 file: {f}")
        # SM8750 residue in the baldur soC / DTS files.
        for base in ("soc/sm8850", "dts", "configs"):
            p = root / base
            if not p.is_dir():
                continue
            for file in p.rglob("*"):
                if file.is_file() and file.suffix in (".dts", ".dtsi", ".config", ".toml", ".h", ".c"):
                    t = file.read_text(encoding="utf-8", errors="ignore").lower()
                    if "0x16000000" in t or "sm8750" in t:
                        errors.append(f"SM8750 residue in {file.relative_to(root)}")


def check_ds3_files(root: Path, errors: list[str]) -> None:
    for rel in DS3_REQUIRED:
        if not (root / rel).is_file():
            errors.append(f"Missing DS-3 deliverable: {rel}")


def check_workflow_policy(root: Path, errors: list[str]) -> None:
    kernel = root / ".github/workflows/macos-kernel.yml"
    if kernel.is_file():
        text = kernel.read_text(encoding="utf-8")
        for needle in ("macos-26", "Xcode_26.6", "native", "prelink",
                       "actions/cache", "UNIXNU_ARTIFACT_RECIPIENT", "age -r",
                       "prelink-report.json"):
            if needle not in text:
                errors.append(f"macos-kernel.yml missing required policy text: {needle}")
    uefi = root / ".github/workflows/uefi.yml"
    if uefi.is_file():
        text = uefi.read_text(encoding="utf-8")
        for needle in ("ubuntu", "SILICIUM_UEFI-phase1", "SILICIUM_UEFI-phase2"):
            if needle not in text:
                errors.append(f"uefi.yml missing: {needle}")
    checks = root / ".github/workflows/checks.yml"
    if checks.is_file():
        text = checks.read_text(encoding="utf-8")
        for needle in ("ci_audit.py", "py_compile", "dtc", "board.toml"):
            if needle not in text:
                errors.append(f"checks.yml missing: {needle}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--skip-ds2", action="store_true",
                        help="tolerate DS-2 owned files not submitted yet")
    parser.add_argument("--root", type=Path, default=ROOT)
    ns = parser.parse_args()
    root = ns.root.resolve()
    errors: list[str] = []

    check_ds3_files(root, errors)
    check_clean_room(root, errors)
    check_toml(root, ns.skip_ds2, errors)
    check_yaml(root, errors)
    check_python(root, errors)
    check_dts(root, ns.skip_ds2, errors)
    check_references(root, ns.skip_ds2, errors)
    check_workflow_policy(root, errors)

    if errors:
        print("AUDIT FAILED:")
        for e in errors:
            print("  -", e)
        raise SystemExit(1)
    print("AUDIT PASSED: source-only clean-room invariants verified.")


if __name__ == "__main__":
    main()
