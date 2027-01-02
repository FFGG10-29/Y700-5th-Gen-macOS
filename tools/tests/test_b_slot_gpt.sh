#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run the real write path against a disposable GPT, including delayed I/O errors.
set -eu
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'cd / && rm -rf "$out"' EXIT
"${CC:-cc}" -O2 -Wall -Wextra -Werror b_slot_guard_host.c -o "$out/check"
cd "$out"
python3 -I - <<'PY'
import os
from pathlib import Path
import struct
import subprocess
from zlib import crc32

sector = 4096


def image(a6, b6):
    # Mirror the mock LUN's partitions 7 and 8. Compute both CRCs independently.
    disk = bytearray(16 * sector)
    entries = bytearray(128 * 128)
    for i, name, attr in [(6, "boot_a", a6), (7, "boot_b", b6)]:
        struct.pack_into("<16s16sQQQ72s", entries, i * 128, b"type", name.encode(),
                         i, i, attr << 48, name.encode("utf-16le"))
    for header, backup, table in [(1, 15, 2), (15, 1, 11)]:
        hdr = bytearray(92)
        struct.pack_into("<8sIIIIQQQQ16sQIII", hdr, 0, b"EFI PART", 0x10000,
                         92, 0, 0, header, backup, 6, 10, b"disk", table,
                         128, 128, crc32(entries))
        struct.pack_into("<I", hdr, 16, crc32(hdr))
        disk[header * sector:header * sector + len(hdr)] = hdr
        disk[table * sector:table * sector + len(entries)] = entries
    return disk


path = Path("gpt.img")
before = image(0x02, 0x3f)
expected = image(0x72, 0x0f)  # A bootable, B active with one try
for fixture, errors in [
    ("gpt-ok", ()),
    ("gpt-fsync", ("fsync GPT",)),
    ("gpt-close", ("close GPT",)),
    ("gpt-both", ("fsync GPT", "close GPT")),
]:
    path.write_bytes(before)
    run = subprocess.run(["./check", "/dev/block/sdf"], env=dict(os.environ, FIXTURE=fixture),
                         capture_output=True, text=True)
    assert run.returncode == (1 if errors else 0), (fixture, run)
    assert path.read_bytes() == expected, f"{fixture}: incorrect primary or backup GPT"
    for error in errors:
        assert error in run.stderr, (fixture, run)
    if errors:
        assert "SET_TRIES1_OK" not in run.stdout + run.stderr, (fixture, run)
    else:
        assert "SET_TRIES1_OK!" in run.stdout, (fixture, run)
    print(f"PASS: {fixture}")
PY
