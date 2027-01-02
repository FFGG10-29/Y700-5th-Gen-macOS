#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Safe boot_b repacker & validator for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur).

Why this exists:
  Under locked-BL + efisp, Qualcomm ABL bypasses the boot_b kernel hash check but still
  enforces the stock AVB vbmeta signature block and rollback_index at the tail of boot_b.
  Flashing a prebuilt boot-baldur-uefi-v4-*.img from a different ZUI/ColorOS build or
  different RAM SKU (12 GB vs 16 GB vs 24 GB) causes a black screen.

This zero-dependency Python 3.9+ utility:
  1. Validates the stock boot_a backup (Android Boot v3/v4 magic, optional AVB footer,
     and refuses Magisk/KernelSU-patched boot_a images unless --force is passed).
  2. Extracts the UEFI kernel payload from either a prebuilt boot-baldur-uefi-v4-*.img
     or a raw kernel image.
  3. Checks 12 GB / 16 GB / 24 GB RAM-SKU consistency when --ram-gb is specified.
  4. Repacks the UEFI kernel into the exact stock boot_a envelope, preserving the stock
     header fields, ramdisk, AVB footer, and vbmeta signature/rollback_index byte-for-byte.
  5. Supports --self-test to verify exact round-trip preservation on any stock boot_a image.
"""

from __future__ import annotations

import argparse
import struct
from pathlib import Path
from typing import Optional, Tuple

BOOT_MAGIC = b"ANDROID!"
AVB_FOOTER_MAGIC = b"AVBf"
AVB_FOOTER_SIZE = 64
PAGE_SIZE_V34 = 4096
PATCH_MARKERS = (b"MAGISK", b"magiskinit", b"kernelsu", b"ksud")


def align_up(val: int, align: int) -> int:
    return (val + align - 1) // align * align


class BootImageInfo:
    def __init__(
        self,
        header_version: int,
        kernel_size: int,
        ramdisk_size: int,
        header_size: int,
        page_size: int,
        kernel_offset: int,
        ramdisk_offset: int,
        ramdisk_aligned_end: int,
        total_size: int,
        has_avb_footer: bool,
        avb_original_image_size: int,
        avb_vbmeta_offset: int,
        avb_vbmeta_size: int,
    ) -> None:
        self.header_version = header_version
        self.kernel_size = kernel_size
        self.ramdisk_size = ramdisk_size
        self.header_size = header_size
        self.page_size = page_size
        self.kernel_offset = kernel_offset
        self.ramdisk_offset = ramdisk_offset
        self.ramdisk_aligned_end = ramdisk_aligned_end
        self.total_size = total_size
        self.has_avb_footer = has_avb_footer
        self.avb_original_image_size = avb_original_image_size
        self.avb_vbmeta_offset = avb_vbmeta_offset
        self.avb_vbmeta_size = avb_vbmeta_size


def parse_boot_image(data: bytes) -> BootImageInfo:
    if len(data) < PAGE_SIZE_V34:
        raise ValueError(f"image too small ({len(data)} bytes)")
    if data[:8] != BOOT_MAGIC:
        raise ValueError("missing ANDROID! boot image magic")

    kernel_size = struct.unpack_from("<I", data, 8)[0]
    ramdisk_size = struct.unpack_from("<I", data, 12)[0]
    # In v3/v4: offset 20 = header_size, offset 40 = header_version, page_size = 4096
    header_size = struct.unpack_from("<I", data, 20)[0]
    header_version = struct.unpack_from("<I", data, 40)[0]
    if header_version not in (3, 4):
        raise ValueError(f"unsupported Android boot header version {header_version} (expected 3 or 4)")
    if header_size < 1580 or header_size > PAGE_SIZE_V34:
        raise ValueError(f"unexpected v{header_version} header_size={header_size}")

    page_size = PAGE_SIZE_V34
    kernel_offset = page_size
    ramdisk_offset = kernel_offset + align_up(kernel_size, page_size)
    ramdisk_aligned_end = ramdisk_offset + align_up(ramdisk_size, page_size)
    if ramdisk_aligned_end > len(data):
        raise ValueError(
            f"truncated boot image: kernel+ramdisk end {ramdisk_aligned_end} > file size {len(data)}"
        )

    has_avb = False
    orig_size = 0
    vbmeta_off = 0
    vbmeta_sz = 0
    if len(data) >= AVB_FOOTER_SIZE:
        footer = data[-AVB_FOOTER_SIZE:]
        if footer[:4] == AVB_FOOTER_MAGIC:
            has_avb = True
            # AvbFooter big-endian layout: magic(4), ver_maj(4), ver_min(4),
            # original_image_size(8), vbmeta_offset(8), vbmeta_size(8)
            orig_size, vbmeta_off, vbmeta_sz = struct.unpack_from(">QQQ", footer, 12)

    return BootImageInfo(
        header_version=header_version,
        kernel_size=kernel_size,
        ramdisk_size=ramdisk_size,
        header_size=header_size,
        page_size=page_size,
        kernel_offset=kernel_offset,
        ramdisk_offset=ramdisk_offset,
        ramdisk_aligned_end=ramdisk_aligned_end,
        total_size=len(data),
        has_avb_footer=has_avb,
        avb_original_image_size=orig_size,
        avb_vbmeta_offset=vbmeta_off,
        avb_vbmeta_size=vbmeta_sz,
    )


def detect_root_patch_markers(stock: bytes, info: BootImageInfo) -> Optional[str]:
    ramdisk = stock[info.ramdisk_offset : info.ramdisk_offset + info.ramdisk_size]
    for marker in PATCH_MARKERS:
        if marker in ramdisk:
            return marker.decode("ascii", errors="replace")
    return None


def extract_uefi_kernel(uefi_data: bytes) -> Tuple[bytes, str]:
    if len(uefi_data) >= PAGE_SIZE_V34 and uefi_data[:8] == BOOT_MAGIC:
        info = parse_boot_image(uefi_data)
        kernel = uefi_data[info.kernel_offset : info.kernel_offset + info.kernel_size]
        if not kernel:
            raise ValueError("UEFI boot image has empty kernel payload")
        return kernel, f"android-boot-v{info.header_version}"
    if len(uefi_data) < 4096:
        raise ValueError(f"raw kernel payload too small ({len(uefi_data)} bytes)")
    return uefi_data, "raw-kernel"


def repack_boot_image(stock: bytes, new_kernel: bytes) -> bytes:
    """Replace kernel payload in stock v3/v4 boot_a while preserving tail AVB/vbmeta intact."""
    info = parse_boot_image(stock)
    if not new_kernel:
        raise ValueError("new kernel payload is empty")

    # Determine tail boundary: everything from tail_start to EOF (boot signature + AVB vbmeta + footer)
    # stays at its exact original byte offset inside the partition image.
    tail_start = info.total_size
    if info.has_avb_footer:
        tail_start = min(tail_start, info.total_size - AVB_FOOTER_SIZE)
        if info.avb_vbmeta_offset > 0:
            tail_start = min(tail_start, info.avb_vbmeta_offset)
    sig_size = 0
    if info.header_version == 4:
        sig_size = struct.unpack_from("<I", stock, 1580)[0]
        if sig_size > 0:
            sig_off = info.ramdisk_aligned_end
            tail_start = min(tail_start, sig_off)

    new_kernel_aligned = align_up(len(new_kernel), info.page_size)
    new_ramdisk_offset = info.kernel_offset + new_kernel_aligned
    new_ramdisk_aligned = align_up(info.ramdisk_size, info.page_size)
    new_payload_end = new_ramdisk_offset + new_ramdisk_aligned

    if new_payload_end > tail_start:
        raise ValueError(
            f"repacked kernel+ramdisk ({new_payload_end} bytes) would overwrite AVB/signature region at {tail_start}"
        )

    out = bytearray(stock)
    # 1. Update kernel_size at header offset 8 (preserving all other v3/v4 header fields;
    #    on v4, if payload shrank and a boot signature existed at the old ramdisk_aligned_end,
    #    clear signature_size so parsers do not read zeroed bytes as a boot signature).
    struct.pack_into("<I", out, 8, len(new_kernel))
    if info.header_version == 4 and sig_size > 0 and new_payload_end != info.ramdisk_aligned_end:
        struct.pack_into("<I", out, 1580, 0)

    # 2. Clear old kernel+ramdisk span up to max(old_end, new_end) before tail_start
    clear_end = min(tail_start, max(info.ramdisk_aligned_end, new_payload_end))
    out[info.kernel_offset : clear_end] = b"\x00" * (clear_end - info.kernel_offset)

    # 3. Write new kernel and preserve original ramdisk bytes
    out[info.kernel_offset : info.kernel_offset + len(new_kernel)] = new_kernel
    if info.ramdisk_size > 0:
        ramdisk_bytes = stock[info.ramdisk_offset : info.ramdisk_offset + info.ramdisk_size]
        out[new_ramdisk_offset : new_ramdisk_offset + info.ramdisk_size] = ramdisk_bytes

    return bytes(out)


SUPPORTED_RAM_GB = (12, 16, 24)


def check_ram_sku_filename(uefi_path: Path, ram_gb: Optional[int]) -> None:
    if ram_gb is None:
        return
    name = uefi_path.name.lower()
    # build-baldur-uefi.sh leaves these two 16 GB outputs unsuffixed.
    if ram_gb != 16 and name in ("baldur-uefi-kernel.img", "boot-baldur-uefi-v4.img"):
        raise SystemExit(
            f"RAM SKU MISMATCH: --ram-gb {ram_gb} specified, but '{uefi_path.name}' is the default 16GB output."
        )
    for sku in SUPPORTED_RAM_GB:
        if sku == ram_gb:
            continue
        other = f"{sku}gb"
        if other in name:
            raise SystemExit(
                f"RAM SKU MISMATCH: --ram-gb {ram_gb} specified, but UEFI filename '{uefi_path.name}' contains '{other}'! "
                f"Never mix 12GB, 16GB, and 24GB boot_b images."
            )


def self_test(stock_path: Path) -> None:
    stock = stock_path.read_bytes()
    info = parse_boot_image(stock)
    orig_kernel = stock[info.kernel_offset : info.kernel_offset + info.kernel_size]
    repacked = repack_boot_image(stock, orig_kernel)
    if repacked != stock:
        raise SystemExit("self-test FAILED: repacked image differs from original stock image")
    print(
        f"self-test PASS: repacked image is byte-for-byte identical "
        f"(v{info.header_version}, size={info.total_size}, kernel={info.kernel_size}, "
        f"ramdisk={info.ramdisk_size}, avb={'yes' if info.has_avb_footer else 'no'})"
    )


def main() -> None:
    ap = argparse.ArgumentParser(description="Safe TB-323FU boot_b repacker & validator")
    ap.add_argument("--self-test", type=Path, metavar="STOCK_BOOT_A",
                    help="Verify round-trip byte-for-byte identity on a stock boot_a image")
    ap.add_argument("--ram-gb", type=int, choices=SUPPORTED_RAM_GB, default=None,
                    help="Optional RAM SKU guard (12, 16, or 24) checked against UEFI image filename")
    ap.add_argument("--force", action="store_true",
                    help="Proceed even if stock boot_a appears patched (e.g. Magisk/KernelSU) or lacks AVB footer")
    ap.add_argument("stock_boot_a", nargs="?", type=Path, help="Original unpatched stock boot_a_backup.img")
    ap.add_argument("uefi_image", nargs="?", type=Path, help="Prebuilt boot-baldur-uefi-v4-{12gb|16gb|24gb}.img or raw kernel")
    ap.add_argument("output_image", nargs="?", type=Path, help="Output boot_b custom image path")
    args = ap.parse_args()

    if args.self_test is not None:
        self_test(args.self_test)
        return

    if not (args.stock_boot_a and args.uefi_image and args.output_image):
        ap.error("Provide STOCK_BOOT_A UEFI_IMAGE OUTPUT_IMAGE, or use --self-test STOCK_BOOT_A")

    check_ram_sku_filename(args.uefi_image, args.ram_gb)

    stock = args.stock_boot_a.read_bytes()
    info = parse_boot_image(stock)

    marker = detect_root_patch_markers(stock, info)
    if marker and not args.force:
        raise SystemExit(
            f"Refusing stock boot_a '{args.stock_boot_a}': detected root patch marker '{marker}' in ramdisk. "
            f"Use an unpatched stock boot_a backup (or pass --force to override)."
        )
    if not info.has_avb_footer and not args.force:
        raise SystemExit(
            f"Refusing stock boot_a '{args.stock_boot_a}': no AVB footer (AVBf) found at EOF. "
            f"Verify this is a full boot_a partition dump (or pass --force)."
        )

    uefi_kernel, src_kind = extract_uefi_kernel(args.uefi_image.read_bytes())
    repacked = repack_boot_image(stock, uefi_kernel)

    # Verify output retains exact size and tail AVB footer/vbmeta
    assert len(repacked) == len(stock)
    if info.has_avb_footer:
        assert repacked[info.avb_vbmeta_offset :] == stock[info.avb_vbmeta_offset :]

    args.output_image.parent.mkdir(parents=True, exist_ok=True)
    args.output_image.write_bytes(repacked)
    print(
        f"OK: wrote {args.output_image} ({len(repacked)} bytes) from {src_kind} "
        f"(uefi_kernel={len(uefi_kernel)} bytes, stock_v={info.header_version}, "
        f"avb_preserved={'yes' if info.has_avb_footer else 'no'})"
    )


if __name__ == "__main__":
    main()
