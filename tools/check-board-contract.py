#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline consistency checker for y700-5th-macos (TB-323FU / baldur) initial project."""

from __future__ import annotations

import hashlib
import importlib.util
import json
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def fail(msg: str) -> None:
    raise SystemExit(f"check-board-contract FAIL: {msg}")


def main() -> None:
    board = tomllib.loads((ROOT / "boards/baldur/board.toml").read_text(encoding="utf-8"))
    gop = tomllib.loads((ROOT / "boards/baldur/gop.toml").read_text(encoding="utf-8"))
    mem = json.loads((ROOT / "boards/baldur/baldur-memory-16gb.json").read_text(encoding="utf-8"))
    mem24 = json.loads((ROOT / "boards/baldur/baldur-memory-24gb.json").read_text(encoding="utf-8"))

    # 1. Display geometry consistency
    w, h = board["display"]["panel"]["active"]
    gw = gop["arm-io"]["gop-display"]["u32"]["framebuffer-width"]
    gh = gop["arm-io"]["gop-display"]["u32"]["framebuffer-height"]
    gs = gop["arm-io"]["gop-display"]["u32"]["framebuffer-stride"]
    if (w, h) != (gw, gh):
        fail(f"panel active {(w, h)} != gop {(gw, gh)}")
    if gs != gw * 4:
        fail(f"gop stride {gs} != width*4 ({gw * 4})")

    # 2. Protected partitions strictly below userdata_first_lba and non-overlapping
    ud = board["installer"]["userdata_first_lba"]
    prot = sorted(board["installer"]["protected"], key=lambda p: p["first"])
    for a, b in zip(prot, prot[1:]):
        if a["last"] >= b["first"]:
            fail(f"protected partition overlap: {a['name']} and {b['name']}")
    if prot[-1]["last"] >= ud:
        fail(f"last protected partition {prot[-1]['name']} ({prot[-1]['last']}) >= userdata_first_lba ({ud})")

    # 3. SecParti.cfg present
    secparti = ROOT / "firmware/baldur/vendor/SecParti.cfg"
    if not secparti.is_file() or secparti.stat().st_size == 0:
        fail("missing firmware/baldur/vendor/SecParti.cfg")
    sec_sha = hashlib.sha256(secparti.read_bytes()).hexdigest()

    # 4. Sm8750Gpu platform-function contract: once Sm8750Gpu registers itself, NativeGopDisplay
    # matches it before AGXAccelerator; both services must delegate to baldur_gpu_platform_function
    # with fence + ceiling support or NativeGopDisplay will treat every swap as Unfinished (black screen).
    agx_src = (ROOT / "xnu-kit/drivers/soc/gpu/BaldurGpu/BaldurAgxAccelerator.cpp").read_text(encoding="utf-8")
    for required in (
        "baldur_gpu_platform_function(",
        '"sm8750-gpu-ceiling"',
        '"native-adreno-fences"',
        '"sm8750-gpu-fence-wait"',
    ):
        if required not in agx_src:
            fail(f"BaldurAgxAccelerator.cpp missing required platform function contract: {required}")
    if agx_src.count("baldur_gpu_platform_function(") < 3:
        fail("Both AGXAccelerator and Sm8750Gpu must call baldur_gpu_platform_function()")

    # 5. Run UEFI MemoryMap validator
    res = subprocess.run(
        [sys.executable, str(ROOT / "firmware/baldur/validate_memory_map.py")],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        fail(f"validate_memory_map.py failed:\n{res.stdout}\n{res.stderr}")

    # 6. Cross-check pack-baldur-esp.py outside spans against 16GB & 24GB granted/reserved maps
    spec = importlib.util.spec_from_file_location("pack_baldur_esp", ROOT / "tools/pack-baldur-esp.py")
    assert spec and spec.loader
    esp_mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(esp_mod)
    dp_base = esp_mod.EXT_DP_SCANOUT_BASE
    dp_end = dp_base + esp_mod.EXT_DP_SCANOUT_SIZE
    uefi_carveouts = (
        (0xA7000000, 0xC2000000, "UEFI_FD..DXE_Heap"),
        (dp_base, dp_end, "EXT_DP_SCANOUT"),
        (0xF0000000, 0xF3800000, "XNU_Payload"),
    )
    for ram_gb, mem_info in ((16, mem), (24, mem24)):
        cfg = esp_mod.RAM_PROFILES[ram_gb]
        granted = mem_info["granted"]
        named_res = mem_info["named_reserved"]
        for base, size in cfg["outside"]:
            end = base + size
            if (base & 0x1FFFFF) or (size & 0x1FFFFF) or size == 0:
                fail(f"{ram_gb}GB outside span {base:#x}+{size:#x} is not 2 MiB-aligned")
            if not any(ga <= base and end <= gb for ga, gb in granted):
                fail(f"{ram_gb}GB outside span {base:#x}..{end:#x} is NOT inside granted HLOS RAM")
            for nr in named_res:
                if base < nr["end"] and nr["start"] < end:
                    fail(
                        f"{ram_gb}GB outside span {base:#x}..{end:#x} overlaps reserved "
                        f"{nr['name']} ({nr['start']:#x}..{nr['end']:#x})"
                    )
            for ca, cb, cname in uefi_carveouts:
                if base < cb and ca < end:
                    fail(f"{ram_gb}GB outside span {base:#x}..{end:#x} overlaps {cname} ({ca:#x}..{cb:#x})")

    print(f"PASS: board.toml + gop.toml ({gw}x{gh}, stride {gs})")
    print(f"PASS: {len(prot)} protected UFS partitions, userdata_first_lba={ud}")
    print(f"PASS: baldur-memory-16gb.json ({len(mem['granted'])} granted spans, {len(mem['named_reserved'])} reserved)")
    print(f"PASS: baldur-memory-24gb.json ({len(mem24['granted'])} granted spans, {len(mem24['named_reserved'])} reserved)")
    print(f"PASS: SecParti.cfg ({secparti.stat().st_size} B, sha256={sec_sha[:16]}...)")
    print(res.stdout.strip())


if __name__ == "__main__":
    main()
