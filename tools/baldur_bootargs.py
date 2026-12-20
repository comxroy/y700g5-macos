#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate the canonical baldur macOS 27.3 kernel boot-args in board.toml.

Checks (always, exit 1 on failure):
  * [payload].kernel_args is a list of non-empty single-token strings;
  * no duplicates;
  * the joined command line is <= 1000 ASCII bytes (DarwinBoot CommandLine
    hard cap is 1023 bytes);
  * no control characters.

Advisory (printed; exit 1 only with --strict): the SM8850P SMP/GIC and GOP
arguments the M2 contract expects the board.toml to carry.
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

try:  # Python 3.11+
    import tomllib
except ModuleNotFoundError:  # pragma: no cover
    import tomli as tomllib  # type: ignore

ROOT = Path(__file__).resolve().parents[1]
BOARD_TOML = ROOT / "board.toml"
MAX_COMMAND_LINE_BYTES = 1000  # DarwinBoot CommandLine hard cap is 1023 bytes

# Advisory: the flags the M2 contract's CPU/GIC/console path relies on.
# SM8850P takes its cross-CPU IPI on SGI 1 (ArmCpu default), not the SM8750P
# Gunyah SPI-IPIs, so armcpu-spi-ipi=1 is deliberately NOT listed here.
ADVISORY_FLAGS = (
    "use_contiguous_hint=0",
    "smp=1",
    "armcpu-self-ipi=1",
    "disable-watchdogd=1",
    "no-lc=1",
    "baldur-early-console=1",
    "baldur-usb-cdc=1",
)
ADVISORY_PREFIXES = ("timebase-hz=",)


def load_bootargs() -> list[str]:
    if not BOARD_TOML.is_file():
        raise SystemExit(f"Missing {BOARD_TOML}")
    data = tomllib.loads(BOARD_TOML.read_text(encoding="utf-8"))
    args = data.get("payload", {}).get("kernel_args", [])
    if not isinstance(args, list) or not all(isinstance(x, str) for x in args):
        raise SystemExit("board.toml [payload].kernel_args must be a list of strings")
    return args


def check_bootargs(args: list[str], *, strict: bool = False) -> str:
    joined = " ".join(args)
    raw_len = len(joined.encode("ascii", errors="strict"))
    if raw_len > MAX_COMMAND_LINE_BYTES:
        raise SystemExit(f"boot-args too long: {raw_len} > {MAX_COMMAND_LINE_BYTES} bytes")
    if len(set(args)) != len(args):
        raise SystemExit("duplicate entries detected in [payload].kernel_args")
    for arg in args:
        if not arg or any(ord(ch) < 32 for ch in arg):
            raise SystemExit(f"invalid kernel_args entry: {arg!r}")
        if any(ch.isspace() for ch in arg):
            raise SystemExit(f"kernel_args entry contains whitespace: {arg!r}")
    missing = [flag for flag in ADVISORY_FLAGS if flag not in args]
    for prefix in ADVISORY_PREFIXES:
        if not any(arg.startswith(prefix) for arg in args):
            missing.append(prefix + "<value>")
    if missing:
        message = "missing advisory boot-args: " + ", ".join(missing)
        if strict:
            raise SystemExit(message)
        print("advisory: " + message)
    return joined


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="validate (default action)")
    parser.add_argument("--print", dest="do_print", action="store_true")
    parser.add_argument("--strict", action="store_true", help="missing advisory flags fail")
    ns = parser.parse_args()
    args = load_bootargs()
    joined = check_bootargs(args, strict=ns.strict)
    if ns.do_print:
        print(joined)
    else:
        print(f"boot-args OK ({len(joined)} bytes, <= {MAX_COMMAND_LINE_BYTES} byte budget)")


if __name__ == "__main__":
    main()
