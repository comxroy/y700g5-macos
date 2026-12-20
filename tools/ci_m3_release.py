#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""End-to-end Stage 2 macOS 27.3 (26C5035r) M3 release builder for baldur (TB323FU / SM8850P).

Builds on a macOS 26 host (Xcode 26.6 + LLVM), from the pinned UniXNU checkout
at .work/UniXNU:
  1. configure + fetch the macOS 27.3 IPSW windows: OS, SystemOS, App and the
     StaticTrustCache / KernelCache components;
  2. generate the owner RSA-3072 policy key and sign the OS / SystemOS / App
     verified-root policies (vroot hash tables);
  3. build and prelink the 4 KiB arm64e baldur kernel with BALDUR_POLICY_DIR,
     producing kernel.macho.lzma and the root-policies vroot bundle;
  4. call scripts/build-baldur-soft-metal.py for the 4K-signed
     NativeSoftMetal.bundle and pack kernel.macho.gpuaddon (NGPUADD2);
  5. build the writable APFS data.dbr seed with make-macos-data-seed.py
     (--skip-setup --auto-login; password from UNIXNU_LAB_PASSWORD or the
     default);
  6. build the owner TrustCache bundle (owner CDHashes + Apple StaticTrustCache);
  7. optionally build userdata-root.img (OS + SystemOS + App + *.vroot objects);
  8. write the Mac17,11 Stage-2 ADT (baldur.adt).

Only age-encrypted artifacts leave the runner: the workflow encrypts
kernel.macho.lzma / kernel.macho.vroot / kernel.macho.trustcache /
kernel.macho.gpuaddon / data.dbr to *.age (and the optional root image to
1 GiB *.age chunks); no plaintext Apple binary is ever uploaded.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

try:  # Python 3.11+
    import tomllib
except ModuleNotFoundError:  # pragma: no cover
    import tomli as tomllib  # type: ignore

ROOT = Path(__file__).resolve().parents[1]
LOCK = json.loads((ROOT / "upstream.lock.json").read_text())
WORK_UX = ROOT / ".work/UniXNU"
DATA_VOLUME_UUID = "B323F000-8850-4D27-9A01-26C5035F0001"
LC_CODE_SIGNATURE = 0x1D


def run(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None,
        input_bytes: bytes | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, input=input_bytes, check=True)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def macho_cdhash(path: Path) -> bytes | None:
    """20-byte truncated SHA-256 CodeDirectory hash of a signed thin arm64e Mach-O."""
    data = path.read_bytes()
    if len(data) < 32 or data[:4] != b"\xcf\xfa\xed\xfe":
        return None
    (ncmds,) = struct.unpack_from("<I", data, 16)
    at = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, at)
        if cmd == LC_CODE_SIGNATURE:
            off, length = struct.unpack_from("<II", data, at + 8)
            blob = data[off : off + length]
            magic, _, count = struct.unpack_from(">III", blob, 0)
            if magic != 0xFADE0CC0:
                raise SystemExit(f"{path}: missing embedded code signature")
            for i in range(count):
                _, start = struct.unpack_from(">II", blob, 12 + 8 * i)
                cd_magic, cd_len = struct.unpack_from(">II", blob, start)
                if cd_magic == 0xFADE0C02 and blob[start + 37] == 2:
                    return hashlib.sha256(blob[start : start + cd_len]).digest()[:20]
            raise SystemExit(f"{path}: no SHA-256 CodeDirectory")
        at += size
    raise SystemExit(f"{path}: Mach-O is not signed")


def valid_trustcache_bundle(data: bytes) -> bool:
    """Exact mirror of DarwinBoot ValidTrustCaches() structural validation."""
    if len(data) < 8:
        return False
    (count,) = struct.unpack_from("<I", data, 0)
    if not 0 < count <= 128 or count > (len(data) - 4) // 4:
        return False
    for idx in range(count):
        start = struct.unpack_from("<I", data, 4 + 4 * idx)[0]
        end = struct.unpack_from("<I", data, 8 + 4 * idx)[0] if idx + 1 < count else len(data)
        if start < 4 + 4 * count or (start & 3) or end > len(data) or end - start < 24:
            return False
        if struct.unpack_from("<I", data, start)[0] != 2:
            return False
        entries = struct.unpack_from("<I", data, start + 20)[0]
        if end - start != 24 + entries * 24:
            return False
        for e in range(entries):
            at = start + 24 + e * 24
            if not 1 <= data[at + 20] <= 4:
                return False
            if e and data[at - 24 : at - 4] >= data[at : at + 20]:
                return False
    return True


def build_trustcache_bundle(owner_hashes: list[bytes], apple_modules: list[bytes], out_path: Path) -> None:
    unique_hashes = sorted(set(owner_hashes))
    if not unique_hashes:
        raise SystemExit("Refusing to build empty owner trustcache module")
    ident = uuid.uuid5(uuid.NAMESPACE_URL, "org.baldur.unixnu.macos27:" + "".join(h.hex() for h in unique_hashes))
    own_mod = struct.pack("<I16sI", 2, ident.bytes, len(unique_hashes)) + b"".join(
        h + bytes([2, 0, 0, 0]) for h in unique_hashes
    )
    modules = [own_mod, *apple_modules]
    offsets: list[int] = []
    cursor = 4 + 4 * len(modules)
    for mod in modules:
        if len(mod) < 24 or struct.unpack_from("<I", mod, 0)[0] != 2:
            raise SystemExit("Invalid version-2 trustcache module")
        offsets.append(cursor)
        cursor += len(mod)
    blob = struct.pack(f"<{len(modules) + 1}I", len(modules), *offsets) + b"".join(modules)
    if not valid_trustcache_bundle(blob):
        raise SystemExit("Generated trustcache bundle failed DarwinBoot ValidTrustCaches check")
    out_path.write_bytes(blob)
    print(f"TrustCache OK: {out_path} ({len(blob)} bytes, {len(modules)} modules, {len(unique_hashes)} owner CDHashes)")


def pad8(data: bytes) -> bytes:
    return data + bytes(-len(data) % 8)


def build_gpu_addon(soft_metal_bundle: Path, out_path: Path) -> None:
    """Pack GPUBundles/NativeSoftMetal.bundle into the NGPUADD2 container."""
    if not (soft_metal_bundle / "Contents/MacOS/NativeSoftMetal").is_file():
        raise SystemExit(f"NativeSoftMetal.bundle has no Contents/MacOS/NativeSoftMetal: {soft_metal_bundle}")
    entries: list[tuple[str, int, bytes]] = []
    bundle_name = soft_metal_bundle.name
    for path in sorted(p for p in soft_metal_bundle.rglob("*") if p.is_file()):
        rel = path.relative_to(soft_metal_bundle).as_posix()
        is_exec = path.parent.name == "MacOS" or path.suffix == ".dylib"
        mode = 0o755 if is_exec else 0o644
        entries.append((f"GPUBundles/{bundle_name}/{rel}", mode, path.read_bytes()))
    entries.append(("GPUBundles/NativeSoftMetal.publish", 0o644, b"1\n"))

    body = bytearray()
    for name, mode, data in entries:
        encoded = name.encode("utf-8") + b"\x00"
        if len(encoded) > 160 or ".." in name.split("/") or name.startswith("/"):
            raise SystemExit(f"Invalid NGPUADD2 path: {name}")
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(encoded), mode, len(data), len(packed)) + pad8(encoded) + pad8(packed)
    blob = b"NGPUADD2" + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + bytes(body)
    out_path.write_bytes(blob)
    print(f"NGPUADD2 addon OK: {out_path} ({len(entries)} files, {len(blob)} bytes)")


def find_vroot_bundle(tree: Path) -> Path:
    """The owner root-policy bundle built by scripts/build-baldur-source-storage.py."""
    candidates = [
        tree / "build/baldur-source-storage/root-policies.bin",
        tree / "build/baldur-source-storage/root_policies.bin",
    ]
    for p in candidates:
        if p.is_file():
            return p
    matches = sorted(tree.glob("build/*/root-policies.bin"))
    if matches:
        return matches[0]
    raise SystemExit(f"root-policies.bin vroot bundle not found under {tree / 'build'}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root-partition", default="unixnu")
    parser.add_argument("--data-gib", type=int, default=None)
    parser.add_argument("--build-root-image", action="store_true")
    parser.add_argument("--data-dbr-cache", type=Path, default=None)
    parser.add_argument("--out", type=Path, default=ROOT / "out/release")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()

    chip_id = os.environ.get("UNIXNU_UNIQUE_CHIP_ID", "").strip()
    if len(chip_id) != 16 or any(c not in "0123456789abcdefABCDEF" for c in chip_id) or chip_id == "0" * 16:
        raise SystemExit("UNIXNU_UNIQUE_CHIP_ID must be a nonzero 16-hex-char string")
    lab_pw = os.environ.get("UNIXNU_LAB_PASSWORD") or "unixnu"
    board = tomllib.loads((ROOT / "board.toml").read_text(encoding="utf-8"))
    os_profile = LOCK["os_profile"]
    defconfig = board["kernel"]["defconfig"]
    data_gib = args.data_gib if args.data_gib is not None else int(board["userdata"]["data_gib"])
    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    if not (WORK_UX / "unixnu").is_file():
        raise SystemExit(f"Missing pinned UniXNU checkout at {WORK_UX}")

    # 1. Configure, fetch and extract the macOS 27.3 IPSW inputs.
    run(["./unixnu", "defconfig", defconfig, "-D", str(ROOT), "--os", os_profile], cwd=WORK_UX)
    run(["./unixnu", "fetch", "-D", str(ROOT), "--os", os_profile], cwd=WORK_UX)

    sys.path.insert(0, str(WORK_UX / "scripts"))
    from unixnu import devicetree as ux_dt  # type: ignore
    from unixnu import ipsw as ux_ipsw  # type: ignore
    from unixnu.cli import parser as ux_parser  # type: ignore
    from unixnu.config import Context  # type: ignore
    from unixnu.ipsw import Ipsw, im4p_payload  # type: ignore
    from unixnu.userdata import disk_blocks, image_size  # type: ignore

    ctx_args = ux_parser().parse_args([
        "build", "userdata", "-D", str(ROOT), "--os", os_profile, "-j", str(args.jobs),
    ])
    ctx = Context(ctx_args)
    ctx.tree.mkdir(parents=True, exist_ok=True)
    source = Ipsw(ctx)
    root_meta = ctx.board["root"]
    windows = ctx.board["userdata"]["windows"]

    raw_images: dict[str, Path] = {}
    for win in windows:
        wname = win["name"]
        comp = win["component"]
        raw_path = source.cache / f"{wname}.raw.dmg"
        expected_sha = root_meta[f"{wname.lower()}_image_sha256"]
        if not raw_path.is_file() or sha256_file(raw_path) != expected_sha:
            dmg = source.disk_image(comp)
            total = image_size(dmg)
            print(f"Extracting raw APFS window {wname} ({total >> 20} MiB) from {dmg.name}...", flush=True)
            tmp_raw = raw_path.with_suffix(".raw.part")
            h = hashlib.sha256()
            with tmp_raw.open("wb") as f:
                for chunk in disk_blocks(dmg, total):
                    f.write(chunk)
                    h.update(chunk)
            got = h.hexdigest()
            if got != expected_sha:
                tmp_raw.unlink(missing_ok=True)
                raise SystemExit(f"{wname}.raw.dmg sha256 {got} != expected {expected_sha}")
            tmp_raw.rename(raw_path)
            if dmg != raw_path and dmg.is_file():
                dmg.unlink()
            aea_file = dmg.with_suffix(dmg.suffix + ".aea")
            if aea_file.is_file():
                aea_file.unlink()
        raw_images[wname] = raw_path
        print(f"Verified raw window {wname}: {raw_path} ({raw_path.stat().st_size} B)")

    kernelcache = ux_ipsw.kernelcache(ctx, source)
    print(f"KernelCache OK: {kernelcache} ({kernelcache.stat().st_size} B)")

    # 2. Owner RSA-3072 policy key + OS/SystemOS/App verified-root policies.
    policy_dir = out_dir / "policies/26C5035r"
    if policy_dir.exists():
        shutil.rmtree(policy_dir)
    policy_dir.mkdir(parents=True)
    run([
        sys.executable, str(WORK_UX / "scripts/make-root-policies.py"),
        "--tree", str(ctx.tree),
        "--output", str(policy_dir),
        "--window", f"OS={raw_images['OS']}:{root_meta['os_volume_uuid']}",
        "--window", f"SystemOS={raw_images['SystemOS']}:{root_meta['systemos_volume_uuid']}",
        "--window", f"App={raw_images['App']}:{root_meta['app_volume_uuid']}",
    ], cwd=WORK_UX)

    # 3. Build + prelink the 4 KiB baldur kernel with the real policy directory.
    k_env = dict(
        os.environ,
        UNIXNU_DEVICE=str(ROOT),
        BALDUR_POLICY_DIR=str(policy_dir),
        BALDUR_REQUIRE_VERIFIED_POLICY="1",
        BALDUR_ROOT_PARTITION=args.root_partition,
        JOBS=str(args.jobs),
    )
    run([sys.executable, str(ROOT / "tools/ci_kernel.py"), "prelink"], cwd=ROOT, env=k_env)
    matches = sorted(ctx.work.rglob("kernel.macho.lzma"))
    if not matches:
        raise SystemExit(f"kernel.macho.lzma not found under {ctx.work}")
    kernel_lzma_out = out_dir / "kernel.macho.lzma"
    shutil.copyfile(matches[0], kernel_lzma_out)
    vroot_bundle = find_vroot_bundle(ctx.tree)
    vroot_out = out_dir / "kernel.macho.vroot"
    shutil.copyfile(vroot_bundle, vroot_out)
    print(f"vroot bundle: {vroot_bundle} -> {vroot_out} ({vroot_out.stat().st_size} B)")

    # 4. NativeSoftMetal.bundle -> NGPUADD2 kernel.macho.gpuaddon.
    softmetal_dir = out_dir / "softmetal"
    if softmetal_dir.exists():
        shutil.rmtree(softmetal_dir)
    run([sys.executable, str(ROOT / "scripts/build-baldur-soft-metal.py"), "--out", str(softmetal_dir)], cwd=ROOT)
    metal_bundle = softmetal_dir / "NativeSoftMetal.bundle"
    if not metal_bundle.is_dir():
        cands = sorted(softmetal_dir.rglob("NativeSoftMetal.bundle"))
        if not cands:
            raise SystemExit(f"NativeSoftMetal.bundle not found under {softmetal_dir}")
        metal_bundle = cands[0]
    gpu_addon = out_dir / "kernel.macho.gpuaddon"
    build_gpu_addon(metal_bundle, gpu_addon)

    # 5. Writable APFS data.dbr seed (admin auto-login + skip-setup).
    data_dbr = out_dir / "data.dbr"
    cache_dbr = args.data_dbr_cache.resolve() if args.data_dbr_cache else None
    if data_dbr.exists():
        data_dbr.unlink()
    if cache_dbr and cache_dbr.is_file() and cache_dbr.stat().st_size > 0:
        shutil.copy2(cache_dbr, data_dbr)
        print(f"Reused cached data.dbr seed: {cache_dbr} ({data_dbr.stat().st_size} B)")
    else:
        raw_seed_dbr = out_dir / "work/data-raw.dbr"
        raw_seed_dbr.parent.mkdir(parents=True, exist_ok=True)
        account_json = json.dumps({"name": "admin", "real_name": "Admin", "password": lab_pw}).encode("utf-8")
        run([
            "sudo", "-n", sys.executable, str(WORK_UX / "scripts/make-macos-data-seed.py"),
            str(raw_images["OS"]), str(raw_seed_dbr),
            "--gib", str(data_gib),
            "--skip-setup",
            "--user-stdin",
            "--auto-login",
            "--volume-uuid", DATA_VOLUME_UUID,
        ], cwd=WORK_UX, input_bytes=account_json)
        shutil.copyfile(raw_seed_dbr, data_dbr)
        if cache_dbr:
            cache_dbr.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(data_dbr, cache_dbr)
            print(f"Cached data.dbr seed to {cache_dbr}")
    print(f"data.dbr OK: {data_dbr} ({data_dbr.stat().st_size} B)")

    # 6. Owner TrustCache bundle: owner CDHashes of the SoftMetal bundle plus Apple StaticTrustCache.
    raw_tc = source.read("StaticTrustCache")
    static_tc_module = im4p_payload(raw_tc) if raw_tc[:1] == b"\x30" else raw_tc
    owner_hashes: list[bytes] = []
    for exe in sorted(p for p in metal_bundle.rglob("*")
                      if p.is_file() and (p.parent.name == "MacOS" or p.suffix == ".dylib")):
        h = macho_cdhash(exe)
        if h is None:
            raise SystemExit(f"Expected a signed Mach-O at {exe}")
        owner_hashes.append(h)
    trustcache_path = out_dir / "kernel.macho.trustcache"
    build_trustcache_bundle(owner_hashes, [static_tc_module], trustcache_path)

    # 7. Optional userdata-root.img with the OS/SystemOS/App windows and *.vroot objects.
    root_img_out: Path | None = None
    if args.build_root_image:
        obj_args: list[str] = []
        for wname in ("OS", "SystemOS", "App"):
            hashes = ctx.tree / f"build/verified-root-{wname}/hashes.bin"
            if not hashes.is_file():
                raise SystemExit(f"Missing verified-root hash table: {hashes}")
            obj_args += ["--object", f"{wname}.vroot={hashes}"]
        run([
            "./unixnu", "build", "userdata",
            "-D", str(ROOT),
            "--os", os_profile,
            *obj_args,
        ], cwd=WORK_UX)
        src_root_img = ctx.work / "userdata/userdata-root.img"
        if not src_root_img.is_file():
            raise SystemExit(f"Expected userdata-root.img at {src_root_img}")
        root_img_out = out_dir / "userdata-root.img"
        shutil.move(str(src_root_img), str(root_img_out))
        for rp in raw_images.values():
            rp.unlink(missing_ok=True)
        print(f"Root image OK: {root_img_out} ({root_img_out.stat().st_size} bytes)")

    # 8. Mac17,11 Stage-2 ADT (PackedRAMDisk + TrustCache + GpuAddon + RootPolicies).
    dtb_path = out_dir / "baldur.dtb"
    run([
        "dtc", "-I", "dts", "-O", "dtb",
        "-i", str(ROOT / "soc/sm8850/dts"),
        "-o", str(dtb_path),
        str(ROOT / "dts/baldur.dts"),
    ])
    adt_bytes = ux_dt.generate(
        dtb_path,
        ctx.board,
        unique_chip_id=chip_id,
        data=True,
        trust=True,
        addon=True,
        root_policies=True,
    )
    adt_path = out_dir / "baldur.adt"
    adt_path.write_bytes(adt_bytes)
    print(f"Stage-2 ADT OK: {adt_path} ({len(adt_bytes)} bytes)")

    manifest = {
        "os_profile": os_profile,
        "root_partition": args.root_partition,
        "data_gib": data_gib,
        "data_volume_uuid": DATA_VOLUME_UUID,
        "kernel_macho_lzma_bytes": kernel_lzma_out.stat().st_size,
        "kernel_macho_lzma_sha256": sha256_file(kernel_lzma_out),
        "kernel_macho_vroot_bytes": vroot_out.stat().st_size,
        "kernel_macho_vroot_sha256": sha256_file(vroot_out),
        "kernel_macho_trustcache_bytes": trustcache_path.stat().st_size,
        "kernel_macho_trustcache_sha256": sha256_file(trustcache_path),
        "kernel_macho_gpuaddon_bytes": gpu_addon.stat().st_size,
        "kernel_macho_gpuaddon_sha256": sha256_file(gpu_addon),
        "data_dbr_bytes": data_dbr.stat().st_size,
        "data_dbr_sha256": sha256_file(data_dbr),
        "baldur_adt_bytes": adt_path.stat().st_size,
        "baldur_adt_sha256": sha256_file(adt_path),
        "root_img_bytes": root_img_out.stat().st_size if root_img_out else None,
        "root_img_sha256": sha256_file(root_img_out) if root_img_out else None,
    }
    (out_dir / "release-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print("Stage-2 macOS 27.3 M3 release build COMPLETE!")


if __name__ == "__main__":
    main()
