#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/repack-baldur-boot.py."""

from __future__ import annotations

import importlib.util
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/repack-baldur-boot.py"

spec = importlib.util.spec_from_file_location("repack_baldur_boot", SCRIPT)
assert spec and spec.loader
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)


def make_android_v4_boot(
    kernel: bytes,
    ramdisk: bytes,
    total_size: int = 256 * 1024,
    with_avb: bool = True,
) -> bytes:
    buf = bytearray(total_size)
    buf[:8] = mod.BOOT_MAGIC
    struct.pack_into("<I", buf, 8, len(kernel))
    struct.pack_into("<I", buf, 12, len(ramdisk))
    struct.pack_into("<I", buf, 20, 1584)  # v4 header_size
    struct.pack_into("<I", buf, 40, 4)     # header_version = 4

    k_off = 4096
    buf[k_off : k_off + len(kernel)] = kernel
    r_off = k_off + mod.align_up(len(kernel), 4096)
    buf[r_off : r_off + len(ramdisk)] = ramdisk

    if with_avb:
        vbmeta_off = total_size - 8192
        vbmeta_sz = 4096
        buf[vbmeta_off : vbmeta_off + 4] = b"AVB0"
        buf[vbmeta_off + 4 : vbmeta_off + 16] = b"ROLLBACK_123"
        footer_off = total_size - mod.AVB_FOOTER_SIZE
        buf[footer_off : footer_off + 4] = mod.AVB_FOOTER_MAGIC
        struct.pack_into(">IIQQQ", buf, footer_off + 4, 1, 0, r_off + len(ramdisk), vbmeta_off, vbmeta_sz)

    return bytes(buf)


def main() -> None:
    stock_kernel = b"\x55" * 10000
    stock_ramdisk = b"\xaa" * 6000
    uefi_kernel = b"\x33" * 24576

    stock = make_android_v4_boot(stock_kernel, stock_ramdisk, with_avb=True)
    uefi_img = make_android_v4_boot(uefi_kernel, b"", total_size=64 * 1024, with_avb=False)

    # 1. Round-trip self-test must be byte-for-byte identical.
    assert mod.repack_boot_image(stock, stock_kernel) == stock

    # 2. Repack UEFI kernel from prebuilt boot image while preserving ramdisk & AVB tail byte-for-byte.
    extracted, kind = mod.extract_uefi_kernel(uefi_img)
    assert extracted == uefi_kernel and kind == "android-boot-v4"
    out = mod.repack_boot_image(stock, extracted)
    assert len(out) == len(stock)
    out_info = mod.parse_boot_image(out)
    assert out_info.kernel_size == len(uefi_kernel)
    assert out_info.ramdisk_size == len(stock_ramdisk)
    assert out[out_info.kernel_offset : out_info.kernel_offset + len(uefi_kernel)] == uefi_kernel
    assert out[out_info.ramdisk_offset : out_info.ramdisk_offset + len(stock_ramdisk)] == stock_ramdisk
    assert out[-8192:] == stock[-8192:]

    # 3. Root-patched stock boot_a detection refuses Magisk ramdisk.
    patched_stock = make_android_v4_boot(stock_kernel, b"init\x00MAGISK\x00end", with_avb=True)
    pinfo = mod.parse_boot_image(patched_stock)
    assert mod.detect_root_patch_markers(patched_stock, pinfo) == "MAGISK"

    # 4. Oversized kernel that would overwrite AVB vbmeta is refused.
    try:
        mod.repack_boot_image(stock, b"\x99" * (250 * 1024))
        raise AssertionError("expected ValueError for oversized kernel")
    except ValueError:
        pass

    # 5. CLI end-to-end --self-test & RAM SKU guard check.
    with tempfile.TemporaryDirectory() as td:
        td_p = Path(td)
        p_stock = td_p / "boot_a_backup.img"
        p_uefi = td_p / "boot-baldur-uefi-v4-16gb.img"
        p_out = td_p / "boot-baldur-uefi-v4-16gb-custom.img"
        p_stock.write_bytes(stock)
        p_uefi.write_bytes(uefi_img)

        subprocess.run([sys.executable, str(SCRIPT), "--self-test", str(p_stock)], check=True)
        subprocess.run([sys.executable, str(SCRIPT), "--ram-gb", "16", str(p_stock), str(p_uefi), str(p_out)], check=True)
        assert p_out.read_bytes() == out

        # build-baldur-uefi.sh omits the RAM suffix only on its 16 GB outputs.
        for name, payload in (("baldur-uefi-kernel.img", uefi_kernel), ("boot-baldur-uefi-v4.img", uefi_img)):
            default_image = td_p / name
            default_image.write_bytes(payload)
            for ram in ("12", "24"):
                rejected = td_p / f"rejected-{ram}.img"
                result = subprocess.run(
                    [sys.executable, str(SCRIPT), "--ram-gb", ram, str(p_stock), str(default_image), str(rejected)],
                    capture_output=True, text=True,
                )
                assert result.returncode != 0 and "RAM SKU MISMATCH" in result.stderr
                assert not rejected.exists()
            mod.check_ram_sku_filename(default_image, 16)

        # Mismatched RAM SKU must fail non-zero.
        r = subprocess.run([sys.executable, str(SCRIPT), "--ram-gb", "12", str(p_stock), str(p_uefi), str(p_out)],
                           capture_output=True, text=True)
        assert r.returncode != 0 and "RAM SKU MISMATCH" in r.stderr

        r24 = subprocess.run([sys.executable, str(SCRIPT), "--ram-gb", "24", str(p_stock), str(p_uefi), str(p_out)],
                             capture_output=True, text=True)
        assert r24.returncode != 0 and "RAM SKU MISMATCH" in r24.stderr

        p_uefi24 = td_p / "boot-baldur-uefi-v4-24gb.img"
        p_out24 = td_p / "boot-baldur-uefi-v4-24gb-custom.img"
        p_uefi24.write_bytes(uefi_img)
        subprocess.run([sys.executable, str(SCRIPT), "--ram-gb", "24", str(p_stock), str(p_uefi24), str(p_out24)], check=True)
        assert p_out24.read_bytes() == out

        r16_on_24 = subprocess.run([sys.executable, str(SCRIPT), "--ram-gb", "16", str(p_stock), str(p_uefi24), str(p_out24)],
                                   capture_output=True, text=True)
        assert r16_on_24.returncode != 0 and "RAM SKU MISMATCH" in r16_on_24.stderr

        r12_on_24 = subprocess.run([sys.executable, str(SCRIPT), "--ram-gb", "12", str(p_stock), str(p_uefi24), str(p_out24)],
                                   capture_output=True, text=True)
        assert r12_on_24.returncode != 0 and "RAM SKU MISMATCH" in r12_on_24.stderr

    # Edge case: AVB footer present with vbmeta_offset == 0 must still protect trailing 64-byte footer.
    no_vbmeta_stock = bytearray(make_android_v4_boot(b"\x11" * 4096, b"\x22" * 4096, total_size=4096 * 12, with_avb=True))
    struct.pack_into(">Q", no_vbmeta_stock, len(no_vbmeta_stock) - 64 + 16, 0)
    repacked_nv = mod.repack_boot_image(bytes(no_vbmeta_stock), b"\x55" * 4096)
    assert repacked_nv[-64:] == bytes(no_vbmeta_stock[-64:])

    # Edge case: v4 image with signature_size > 0 clears stale signature_size when payload shrinks.
    sig_stock = bytearray(make_android_v4_boot(b"\x11" * 8192, b"\x22" * 4096, total_size=4096 * 16, with_avb=True))
    struct.pack_into("<I", sig_stock, 1580, 4096)
    repacked_sig = mod.repack_boot_image(bytes(sig_stock), b"\x77" * 4096)
    assert struct.unpack_from("<I", repacked_sig, 1580)[0] == 0

    print("test_repack_baldur_boot: ALL PASS")


if __name__ == "__main__":
    main()
