#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Find Mach-O arm64e objects whose C function pointers are signed without type diversity (compiled without -mkernel).

XNU and C++ kext objects sign and authenticate function pointers with type diversity; calling across an
untyped boundary triggers an immediate PAC failure panic at runtime.

Usage:
  check-pac.py [--objdump TOOL] ARCHIVE_OR_OBJ_OR_JSON...

Exit code:
  0 when all inspected objects are clean; 1 when any untyped PAC instruction or authenticated data pointer is found.
"""
import argparse
import json
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile

UNTYPED_PAC_RE = re.compile(r'\t(?:paciza|blraaz|braaz)\b')


def zero_data_pointers(data):
    """Count ARM64_RELOC_AUTHENTICATED_POINTER (type 11) entries with diversity=0, addr_div=0, key=IA."""
    if len(data) < 32:
        return 0
    if struct.unpack_from('<I', data, 0)[0] != 0xfeedfacf:
        return 0
    ncmds = struct.unpack_from('<I', data, 16)[0]
    off = 32
    count = 0
    for _ in range(ncmds):
        if off + 8 > len(data):
            break
        cmd, size = struct.unpack_from('<2I', data, off)
        if size < 8 or off + size > len(data):
            break
        if cmd == 0x19 and off + 68 <= len(data):  # LC_SEGMENT_64
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            for i in range(nsects):
                at = off + 72 + 80 * i
                if at + 64 > off + size:
                    break
                fileoff, _, reloff, nreloc = struct.unpack_from('<4I', data, at + 48)
                for r in range(nreloc):
                    pos = reloff + 8 * r
                    if pos + 8 > len(data):
                        break
                    address, info = struct.unpack_from('<iI', data, pos)
                    if (info >> 28) != 11:
                        continue
                    word_off = fileoff + address
                    if word_off < 0 or word_off + 8 > len(data):
                        continue
                    word = struct.unpack_from('<Q', data, word_off)[0]
                    diversity = (word >> 32) & 0xffff
                    addr_div = (word >> 48) & 1
                    key = (word >> 49) & 3
                    if diversity == 0 and addr_div == 0 and key == 0:
                        count += 1
        off += size
    return count


def find_objdump(override=None):
    if override:
        return [override]
    env_tool = os.environ.get('LLVM_OBJDUMP')
    if env_tool:
        return [env_tool]
    if platform.system() == 'Darwin' and shutil.which('xcrun'):
        return ['xcrun', 'llvm-objdump']
    for candidate in ('llvm-objdump', 'llvm-objdump-21', 'llvm-objdump-20', 'llvm-objdump-19', 'llvm-objdump-18'):
        path = shutil.which(candidate)
        if path:
            return [path]
    if shutil.which('objdump'):
        return ['objdump']
    raise SystemExit('check-pac.py: no llvm-objdump / objdump tool found (pass --objdump or set LLVM_OBJDUMP)')


def check_object(path, objdump_cmd):
    proc = subprocess.run([*objdump_cmd, '-d', str(path)], capture_output=True, text=True)
    code = len(UNTYPED_PAC_RE.findall(proc.stdout))
    words = zero_data_pointers(path.read_bytes())
    return code, words


def expand_inputs(raw_inputs):
    expanded = []
    for item in raw_inputs:
        p = Path(item).resolve()
        if p.suffix == '.json':
            entries = json.loads(p.read_text(encoding='utf-8'))
            for entry in entries:
                expanded.append(Path(entry).resolve())
        else:
            expanded.append(p)
    return expanded


def main(argv=None):
    parser = argparse.ArgumentParser(description='Detect untyped arm64e PAC function pointers in Mach-O archives/objects.')
    parser.add_argument('--objdump', help='Path to llvm-objdump binary (default: auto-detect)')
    parser.add_argument('inputs', nargs='+', help='Archive (.a), object (.o), or objects.json manifest(s)')
    args = parser.parse_args(argv)

    objdump_cmd = find_objdump(args.objdump)
    bad = 0
    for target in expand_inputs(args.inputs):
        if not target.is_file():
            print(f'check-pac.py: missing file: {target}', file=sys.stderr)
            return 2
        if target.suffix == '.a':
            with tempfile.TemporaryDirectory() as tmp:
                listing = subprocess.run(['ar', '-t', str(target)], capture_output=True, text=True, check=True).stdout.splitlines()
                members = [m for m in listing if m and not m.startswith('__.SYMDEF')]
                if len(set(members)) != len(members):
                    print(f'{target.name}: duplicate archive member names; checking last extraction of each')
                subprocess.run(['ar', '-x', str(target)], cwd=tmp, check=True)
                found = []
                for member in sorted(set(members)):
                    obj = Path(tmp, member)
                    obj.chmod(0o600)
                    code, words = check_object(obj, objdump_cmd)
                    if code or words:
                        found.append(f'    {member}: code {code}, data {words}')
                print(f'{target.name}: {len(set(members))} objects, {len(found)} with untyped function pointers')
                if found:
                    print('\n'.join(found))
                bad += len(found)
        else:
            code, words = check_object(target, objdump_cmd)
            if code or words:
                print(f'{target.name}: code {code}, data {words}')
                bad += 1
            else:
                print(f'{target.name}: 1 object, 0 with untyped function pointers')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
