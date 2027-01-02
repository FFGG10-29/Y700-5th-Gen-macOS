#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build, sign and stage BaldurVideoService.bundle for sandboxed VideoToolbox decoding.

Stages into <work>/install/System/Library/Video/Plug-Ins/BaldurVideoService.bundle.
Cross-compile env (matching xnu-kit/userland/camera-extension/build.py):
  SDK, CC, LD, SIGNER (required), ARCH (optional, default arm64e).
"""
import argparse
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys

SOURCE = Path(__file__).resolve().parent
PROJECT = SOURCE.parents[1]
VIDEO = PROJECT / 'drivers/soc/video'
BOARD_TOML = PROJECT / 'boards/baldur/board.toml'
FIRMWARE_LOCK = PROJECT / 'pins/vendor-firmware.lock.toml'

NAME = 'BaldurVideoService'
BUNDLE_ID = 'org.baldur.video.service'
BUNDLE = f'System/Library/Video/Plug-Ins/{NAME}.bundle'
FACTORY = 'BaldurVideoServiceCreateInstance'
# Above Apple's software decoders and strictly below the kernel driver's 400 so
# non-sandboxed clients continue decoding in-process through Sm8750VideoVTParavirt.
RATING = 300


def host_inventory(work: Path) -> list[dict]:
    """Generate the authoritative decoder inventory from Sm8750VideoVTContract.h."""
    work.mkdir(parents=True, exist_ok=True)
    board_header = work / 'BaldurVideoBoard.h'
    subprocess.run([sys.executable, str(VIDEO / 'video-pin.py'), str(BOARD_TOML),
                    str(FIRMWARE_LOCK), str(board_header)], check=True)
    tool = work / 'video-service-inventory'
    cxx = os.environ.get('CXX', 'c++')
    subprocess.run([cxx, '-std=c++17', '-O1', '-w', '-I', str(work), '-I', str(VIDEO),
                    '-I', str(VIDEO / 'vt'), str(SOURCE / 'inventory.cpp'), '-o', str(tool)], check=True)
    return plistlib.loads(subprocess.run([str(tool)], check=True, stdout=subprocess.PIPE).stdout)


def service_codec_map() -> dict[str, str]:
    """Extract {fourcc: paravirtualized decoder ID} from BaldurVideoService.c."""
    src = (SOURCE / f'{NAME}.c').read_text(encoding='utf-8')
    matches = re.findall(
        r"case BALDUR_FOURCC\('(\w)',\s*'(\w)',\s*'(\w)',\s*'(\w)'\):\s*"
        r"name = \"paravirtualized:([\w.]+)\"",
        src,
    )
    return {a + b + c + d: vt_id for a, b, c, d, vt_id in matches}


def info_plist(entries: list[dict], arch: str = 'arm64e') -> dict:
    """Build Info.plist from the driver's inventory and cross-check BaldurVideoService.c."""
    named = service_codec_map()
    known = {item['Entry']['VTCodecType'][0]: item['Entry']['CMClassImplementationID'] for item in entries}
    if named != known:
        raise SystemExit(f'{NAME}.c requests {named}, but Sm8750VideoCaps.h advertises {known}')
    # Keys match AppleVideoDecoder.bundle; omitting VTAllowSandboxedDecode lets
    # VTDecoderXPCService select this bundle for sandboxed clients.
    implementations = [{
        'CMClassID': 'com.apple.videotoolbox.videodecoder',
        'CMClassImplementationID': f'{BUNDLE_ID}.{item["Codec"]}',
        'CMClassImplementationName': item['Entry']['CMClassImplementationName'] + ' service',
        'CMClassImplementationVersion': 1,
        'CMExecutableArchitectures': [arch],
        'CMFactoryFunction': FACTORY,
        'CMMatchingInfo': {
            'VTCodecType': item['Entry']['VTCodecType'],
            'VTDecoderCapabilities': item['Entry']['VTDecoderCapabilities'],
            'VTIsHardwareAccelerated': True,
            'VTRating': RATING,
        },
    } for item in entries]
    return {
        'CFBundleDevelopmentRegion': 'en',
        'CFBundleExecutable': NAME,
        'CFBundleIdentifier': BUNDLE_ID,
        'CFBundleInfoDictionaryVersion': '6.0',
        'CFBundleName': NAME,
        'CFBundlePackageType': 'BNDL',
        'CFBundleShortVersionString': '1.0',
        'CFBundleSupportedPlatforms': ['MacOSX'],
        'CFBundleVersion': '1',
        'CMClassImplementations': implementations,
        'LSMinimumSystemVersion': '14.0',
    }


def build(work: Path) -> Path:
    work = work.resolve()
    sdk, cc, ld, signer = (os.environ[k] for k in ('SDK', 'CC', 'LD', 'SIGNER'))
    arch = os.environ.get('ARCH', 'arm64e')

    entries = host_inventory(work / 'video-service')
    plist = info_plist(entries, arch=arch)

    bundle = work / 'install' / BUNDLE
    shutil.rmtree(bundle, ignore_errors=True)
    binary = bundle / 'Contents/MacOS' / NAME
    binary.parent.mkdir(parents=True, exist_ok=True)
    (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(plist, fmt=plistlib.FMT_XML))

    obj = work / f'{NAME}.o'
    subprocess.run([cc, '-target', f'{arch}-apple-macos14.0', '-isysroot', sdk, '-std=c11',
                    '-O2', '-Wall', '-Wextra', '-Werror',
                    '-fvisibility=hidden', '-c', str(SOURCE / f'{NAME}.c'), '-o', str(obj)], check=True)
    subprocess.run([ld, '-arch', arch, '-platform_version', 'macos', '14.0', '26.1',
                    '-syslibroot', sdk, '-bundle', '-o', str(binary), str(obj),
                    '-framework', 'VideoToolbox', '-framework', 'CoreFoundation', '-lSystem'], check=True)
    binary.chmod(0o755)
    subprocess.run([signer, 'sign', '--config-file', '/dev/null', str(bundle)], check=True)
    binary.chmod(0o755)
    return bundle


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('work', type=Path, help='Build work directory (output in <work>/install/...)')
    ap.add_argument('--write-plist', type=Path, default=None,
                    help='Only generate and write Info.plist to the given path without cross-compiling')
    args = ap.parse_args()
    if args.write_plist is not None:
        plist = info_plist(host_inventory(args.work.resolve() / 'video-service'))
        args.write_plist.write_bytes(plistlib.dumps(plist, fmt=plistlib.FMT_XML))
        return
    bundle = build(args.work)
    print(f'BaldurVideoService: {bundle}')


if __name__ == '__main__':
    main()
