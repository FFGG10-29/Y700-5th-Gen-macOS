#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check Mach-O archives, objects, or objects.json manifests for undefined symbols and duplicate strong definitions.

Usage:
  check-undef.py [--kernel PATH]... [--other PATH]... [--nm TOOL] [--fail-on-duplicate] INPUT...

Exit code:
  0 when all undefined symbols resolve against --kernel / --other / INPUTs (and no duplicate if --fail-on-duplicate);
  1 when any symbol is missing.
"""
import argparse
import glob
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys


def find_nm(override=None):
    if override:
        return [override], False
    env_tool = os.environ.get('LLVM_NM')
    if env_tool:
        return [env_tool], False
    if platform.system() == 'Darwin' and shutil.which('xcrun'):
        return ['xcrun', 'nm'], True
    for candidate in ('llvm-nm', 'llvm-nm-21', 'llvm-nm-20', 'llvm-nm-19', 'llvm-nm-18', 'nm'):
        path = shutil.which(candidate)
        if path:
            return [path], False
    raise SystemExit('check-undef.py: no nm / llvm-nm tool found (pass --nm or set LLVM_NM)')


def run_nm(nm_cmd, darwin_mode, path):
    flags = ['-m'] if darwin_mode else ['-P']
    proc = subprocess.run([*nm_cmd, *flags, str(path)], text=True, capture_output=True)
    return proc.stdout.splitlines()


def expand_inputs(raw_inputs):
    out = []
    for item in raw_inputs:
        p = Path(item).resolve()
        if p.suffix == '.json':
            for entry in json.loads(p.read_text(encoding='utf-8')):
                out.append(str(Path(entry).resolve()))
        else:
            out.append(str(p))
    return out


def scan(path, nm_cmd, darwin_mode, weakref):
    defined, weak_def, undef = set(), set(), {}
    member = os.path.basename(path)
    for line in run_nm(nm_cmd, darwin_mode, path):
        if not line:
            continue
        if line.endswith(':'):
            member = line.rstrip(':')
            continue
        parts = line.split()
        if not parts:
            continue
        if darwin_mode:
            if line.endswith('.ptrauth'):
                continue
            sym = parts[-1]
            if '(undefined)' in line:
                undef.setdefault(sym, []).append(member)
                if 'weak' in line:
                    weakref.add(sym)
            elif ' external ' in line:
                (weak_def if 'weak' in line else defined).add(sym)
        else:
            # POSIX nm -P format: <symbol> <type> [<value> [<size>]]
            if len(parts) < 2:
                continue
            sym, stype = parts[0], parts[1]
            if sym.endswith('.ptrauth'):
                continue
            if stype in ('U', 'u'):
                undef.setdefault(sym, []).append(member)
            elif stype == 'w':
                undef.setdefault(sym, []).append(member)
                weakref.add(sym)
            elif stype in ('W', 'V'):
                weak_def.add(sym)
            elif stype.isupper():
                defined.add(sym)
    return defined, weak_def, undef


def load_kernel_symbols(kernel_paths, nm_cmd, darwin_mode):
    syms = set()
    for obj in kernel_paths:
        if not os.path.exists(obj):
            continue
        inside = True
        for line in run_nm(nm_cmd, darwin_mode, obj):
            if darwin_mode:
                if line.startswith('Symbols for '):
                    inside = line.startswith('Symbols for com.apple.kernel:')
                elif inside and '(undefined)' not in line and line.split():
                    syms.add(line.split()[-1])
            else:
                parts = line.split()
                if len(parts) >= 2 and parts[1] not in ('U', 'u', 'w'):
                    syms.add(parts[0])
    return syms


def discover_defaults(repo_root):
    kernels = []
    for pattern in (
        'build/*/xnu*/**/mach.development.*',
        'build/*/kernel/kernel.macho',
        'xnu-kit/out/**/mach.development.*',
    ):
        kernels.extend(glob.glob(str(repo_root / pattern), recursive=True))
    return sorted(set(kernels))


def main(argv=None):
    parser = argparse.ArgumentParser(description='Check archives/objects for undefined or duplicate strong symbols.')
    parser.add_argument('--kernel', action='append', default=[], help='Kernel Mach-O / unstripped binary path (repeatable)')
    parser.add_argument('--other', action='append', default=[], help='Additional archive/object/manifest providing symbols (repeatable)')
    parser.add_argument('--nm', help='Path to nm / llvm-nm binary (default: auto-detect)')
    parser.add_argument('--fail-on-duplicate', action='store_true', help='Exit 1 if duplicate strong symbols are found')
    parser.add_argument('inputs', nargs='+', help='Archive (.a), object (.o), or objects.json manifest(s) to check')
    args = parser.parse_args(argv)

    nm_cmd, darwin_mode = find_nm(args.nm)
    repo_root = Path(__file__).resolve().parent.parent
    kernel_paths = args.kernel if args.kernel else discover_defaults(repo_root)
    kernel = load_kernel_symbols(kernel_paths, nm_cmd, darwin_mode)

    given = expand_inputs(args.inputs)
    given_set = set(given)
    others = [p for p in expand_inputs(args.other) if p not in given_set]

    weakref = set()
    provided, multi, strong = {}, {}, {}
    for p in others + given:
        defined, weak_def, _ = scan(p, nm_cmd, darwin_mode, weakref)
        base = os.path.basename(p)
        for sym in defined:
            if sym in strong:
                multi.setdefault(sym, {strong[sym]}).add(base)
            strong.setdefault(sym, base)
            provided.setdefault(sym, base)
        for sym in weak_def:
            provided.setdefault(sym, base)

    missing = 0
    for p in given:
        _, _, undef = scan(p, nm_cmd, darwin_mode, weakref)
        for sym, members in sorted(undef.items()):
            if sym not in kernel and sym not in provided:
                missing += 1
                tag = ' (weak import)' if sym in weakref else ''
                used_by = ', '.join(sorted(set(members)))[:160]
                print(f'MISSING{tag} {sym} used by {used_by}')

    given_names = {os.path.basename(g) for g in given}
    dups = 0
    for sym, owners in sorted(multi.items()):
        if owners & given_names:
            dups += 1
            print('DUPLICATE', sym, sorted(owners))

    print(f'{len(given)} checked, {missing} missing, {dups} duplicate')
    if missing or (args.fail_on_duplicate and dups):
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
