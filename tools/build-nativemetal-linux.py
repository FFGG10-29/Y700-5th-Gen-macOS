#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-compile Baldur's NMAdrenoMetal.bundle (Adreno 840, arm64e, macOS 27.0) on x86_64 Linux.

No Mac or GitHub Actions macOS runner required:
  - Mesa compiler static libs + C++ + ObjC++: LLVM 21 inside gunyahvm-macos-kit-build
  - Rust FFI staticlib (arm64e-apple-darwin, -Z build-std): host rustup toolchain (1.98.0)
  - Final Mach-O arm64e bundle link: real Apple ld-classic via Darling (gunyahvm-macos-appleclang)
  - PAC indirect-branch rewrite: UniXNU rust-pac-rewrite.py (asserts 0 x30 left)
  - Ad-hoc 4 KiB bundle signing: build/xnu-sm8850/graphics-tools/rcodesign
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import plistlib
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH_DIR = ROOT / "patches/nativemetal"

ICELAND_REPO = "https://github.com/mzakamin-hub/iceland-gpu-userland.git"
ICELAND_COMMIT = "45cb1b60c373de3d0a68f5daa98062b6843d69bb"
NM_REPO = "https://github.com/UniXNU/NativeMetal.git"
NM_COMMIT = "e6fc48081f8ccf01c17d11fe4aabb98128549158"

BUILD_IMAGE = "gunyahvm-macos-kit-build:1a685a24600754c0"
DARLING_IMAGE = "gunyahvm-macos-appleclang:20260608"
TARGET = "arm64e-apple-macos27.0"
RUST = os.environ.get("NM_RUST", "1.98.0")

MESA_OPTS = (
    "-Dbuildtype=release -Dgallium-drivers= -Dvulkan-drivers= -Dfreedreno-kmds= -Dplatforms= -Dglx=disabled "
    "-Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled "
    "-Dxmlconfig=disabled -Dshader-cache=enabled -Dtools=freedreno -Dbuild-tests=false -Dvideo-codecs= "
    "-Dvulkan-layers= -Dzstd=disabled -Dlibunwind=disabled -Db_staticpic=true"
)
MESA_LIBS = [
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
]
PAC_IMPORTS = [
    "_pthread_create",
    "__tlv_atexit",
    "_atexit",
    "___cxa_atexit",
    "__dyld_register_func_for_add_image",
    "__Unwind_Backtrace",
    "_dlsym",
]


def step(msg: str) -> None:
    print(f"== {msg}", flush=True)


def run(cmd: list[str], **kwargs) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, check=True, **kwargs)


def git_fetch_pin(repo_dir: Path, url: str, commit: str, sparse_path: str | None = None) -> None:
    if (repo_dir / ".git").is_dir():
        r = subprocess.run(["git", "-C", str(repo_dir), "rev-parse", "HEAD"], capture_output=True, text=True)
        if r.returncode == 0 and r.stdout.strip() == commit:
            run(["git", "-C", str(repo_dir), "checkout", "-q", "-f", commit])
            run(["git", "-C", str(repo_dir), "clean", "-qfd"])
            return
    shutil.rmtree(repo_dir, ignore_errors=True)
    repo_dir.mkdir(parents=True, exist_ok=True)
    run(["git", "init", "-q", str(repo_dir)])
    run(["git", "-C", str(repo_dir), "fetch", "-q", "--depth", "1", url, commit])
    if sparse_path:
        run(["git", "-C", str(repo_dir), "checkout", "-q", "FETCH_HEAD", "--", sparse_path])
    else:
        run(["git", "-C", str(repo_dir), "checkout", "-q", "FETCH_HEAD"])


def docker_build(work: Path, sdk: Path, script: str, network: bool = False) -> None:
    cmd = [
        "docker", "run", "--rm",
        "--user", f"{os.getuid()}:{os.getgid()}",
        "-e", "HOME=/tmp",
        "-v", f"{work.resolve()}:/work",
        "-v", f"{sdk.resolve()}:/sdk:ro",
        "-v", f"{PATCH_DIR.resolve()}:/patches:ro",
    ]
    if not network:
        cmd += ["--network", "none"]
    cmd += [BUILD_IMAGE, "bash", "-euo", "pipefail", "-c", script]
    run(cmd)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--work", type=Path, default=ROOT / "build/nm-linux")
    ap.add_argument("--sdk", type=Path, default=ROOT.parent / "inputs/MacOSX26.1.sdk")
    ap.add_argument("--apple-tools", type=Path, default=ROOT / "build/xnu-sm8850/graphics-tools/apple-tools")
    ap.add_argument("--rcodesign", type=Path, default=ROOT / "build/xnu-sm8850/graphics-tools/rcodesign")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 8)))
    ap.add_argument("--install", action="store_true", help="Install built bundle into build/baldur-fw/metal-addon/GPUBundles/")
    args = ap.parse_args()

    work = args.work.resolve()
    sdk = args.sdk.resolve()
    apple_tools = args.apple_tools.resolve()
    rcodesign = args.rcodesign.resolve()

    for label, p in (
        ("MacOSX SDK", sdk / "SDKSettings.json"),
        ("Apple ld-classic", apple_tools / "Library/Developer/CommandLineTools/usr/bin/ld-classic"),
        ("rcodesign", rcodesign),
    ):
        if not p.is_file():
            raise SystemExit(f"Missing required {label}: {p}")

    work.mkdir(parents=True, exist_ok=True)
    iceland_dir = work / "iceland"
    nm_dir = work / "nm"
    mesa_dir = work / "mesa"
    ux_dir = work / "ux"

    step("1. Fetch pinned sources & apply iceland + Baldur patch stack")
    git_fetch_pin(iceland_dir, ICELAND_REPO, ICELAND_COMMIT)
    git_fetch_pin(nm_dir, NM_REPO, NM_COMMIT)

    iceland_patches = sorted((iceland_dir / "patches/nativemetal-nm").glob("*.patch"))
    run([
        "git", "-C", str(nm_dir),
        "-c", "user.name=ci", "-c", "user.email=ci@invalid", "-c", "commit.gpgsign=false",
        "am", "-q", *(str(p) for p in iceland_patches),
    ])
    print(f"   Base: NativeMetal {NM_COMMIT[:12]} + {len(iceland_patches)} iceland patches", flush=True)

    baldur_nm_patches = sorted(PATCH_DIR.glob("*.patch"))
    for p in baldur_nm_patches:
        print(f"   baldur nm: {p.name}", flush=True)
        with p.open("rb") as f:
            run(["patch", "-s", "-d", str(nm_dir), "-p1"], stdin=f)
        txt = p.read_text(encoding="utf-8", errors="replace")
        if re.search(r"^(\+\+\+|---)\s+\S+/cpp/air-to-nir/", txt, re.M):
            shutil.copyfile(p, iceland_dir / "patches/nativemetal-nm" / f"9-baldur-{p.name}")

    pins = json.loads((iceland_dir / "pins/inputs.json").read_text(encoding="utf-8"))
    ux_commit = pins["unixnu"]["commit"]
    pac_script = ux_dir / "scripts/rust-pac-rewrite.py"
    if not pac_script.is_file():
        git_fetch_pin(ux_dir, "https://github.com/UniXNU/UniXNU", ux_commit, "scripts/rust-pac-rewrite.py")

    mesa_pin = pins["mesa_nm"]
    git_fetch_pin(mesa_dir, mesa_pin["mirror"], mesa_pin["base"])
    got_tree = subprocess.check_output(["git", "-C", str(mesa_dir), "rev-parse", "HEAD^{tree}"], text=True).strip()
    assert got_tree == mesa_pin["tree"], f"Mesa tree mismatch: {got_tree} != {mesa_pin['tree']}"

    nm_mesa_patches = sorted((nm_dir / "patches").glob("000*.patch"))
    for p in nm_mesa_patches:
        with p.open("rb") as f:
            run(["patch", "-s", "-d", str(mesa_dir), "-p1"], stdin=f)
    (iceland_dir / "patches/mesa-iceland-nm").mkdir(parents=True, exist_ok=True)
    baldur_mesa_patches = sorted((PATCH_DIR / "mesa").glob("*.patch"))
    for p in baldur_mesa_patches:
        print(f"   baldur mesa: {p.name}", flush=True)
        with p.open("rb") as f:
            run(["patch", "-s", "-d", str(mesa_dir), "-p1"], stdin=f)
        shutil.copyfile(p, iceland_dir / "patches/mesa-iceland-nm" / f"9-baldur-{p.name}")

    nm_build_tag = subprocess.check_output(
        [sys.executable, str(iceland_dir / "scripts/nm-build-tag.py"), NM_COMMIT, str(iceland_dir)],
        text=True,
    ).strip()
    assert re.fullmatch(r"[0-9a-f]{12}", nm_build_tag), f"Bad build tag: {nm_build_tag!r}"
    (work / "build-tag.txt").write_text(nm_build_tag + "\n", encoding="utf-8")
    print(f"   Baldur NativeMetal build tag: {nm_build_tag}", flush=True)

    step("2. Build Mesa compiler static libraries (cached)")
    h = hashlib.sha256()
    for p in (*nm_mesa_patches, *baldur_mesa_patches):
        h.update(p.read_bytes())
    h.update(f"{MESA_OPTS} {' '.join(MESA_LIBS)} {TARGET} {mesa_pin['tree']} llvm21".encode())
    mesa_key = h.hexdigest()[:16]
    mesa_done = work / f"build-mesa/.done-{mesa_key}"
    if not mesa_done.is_file():
        mesa_libs_str = " ".join(MESA_LIBS)
        docker_build(work, sdk, f"""
cd /work
cat > cross.ini <<'EOF'
[binaries]
c = ['/usr/lib/llvm-21/bin/clang']
cpp = ['/usr/lib/llvm-21/bin/clang++']
objc = ['/usr/lib/llvm-21/bin/clang']
ar = '/usr/lib/llvm-21/bin/llvm-ar'
strip = '/usr/lib/llvm-21/bin/llvm-strip'
pkg-config = '/usr/bin/false'
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'
[properties]
needs_exe_wrapper = true
[built-in options]
c_args = ['-target', '{TARGET}', '-isysroot', '/sdk']
cpp_args = ['-target', '{TARGET}', '-isysroot', '/sdk']
objc_args = ['-target', '{TARGET}', '-isysroot', '/sdk']
c_link_args = ['-target', '{TARGET}', '-isysroot', '/sdk', '-fuse-ld=lld']
cpp_link_args = ['-target', '{TARGET}', '-isysroot', '/sdk', '-fuse-ld=lld']
objc_link_args = ['-target', '{TARGET}', '-isysroot', '/sdk', '-fuse-ld=lld']
EOF
rm -rf build-mesa
meson setup build-mesa mesa --cross-file cross.ini {MESA_OPTS} > mesa-setup.log 2>&1 || {{ tail -40 mesa-setup.log; exit 1; }}
ninja -C build-mesa -j {args.jobs} {mesa_libs_str} > mesa-build.log 2>&1 || {{ tail -60 mesa-build.log; exit 1; }}
touch build-mesa/.done-{mesa_key}
""")
    else:
        print(f"   Reusing cached build-mesa ({mesa_key})", flush=True)

    step("3. Build Rust FFI staticlib for arm64e-apple-darwin (-Z build-std)")
    rust_env = os.environ.copy()
    rust_env["RUSTC_BOOTSTRAP"] = "1"
    rust_env["MACOSX_DEPLOYMENT_TARGET"] = "27.0"
    rust_env["RUSTFLAGS"] = "--print native-static-libs"
    rust_log = work / "rust-build.log"
    with rust_log.open("w", encoding="utf-8") as lf:
        r = subprocess.run(
            [
                "cargo", f"+{RUST}", "build",
                "--manifest-path", str(nm_dir / "Cargo.toml"),
                "-p", "native-metal-v2-ffi",
                "--target-dir", str(work / "rust-target"),
                "--release",
                "--target", "arm64e-apple-darwin",
                "-Z", "build-std=std,panic_unwind",
                "-j", str(args.jobs),
                "-v",
            ],
            env=rust_env,
            stdout=lf,
            stderr=subprocess.STDOUT,
        )
    if r.returncode != 0:
        print(rust_log.read_text(encoding="utf-8", errors="replace")[-4000:], file=sys.stderr)
        raise SystemExit(r.returncode)
    m = re.findall(r"native-static-libs:\s*(.+)", rust_log.read_text(encoding="utf-8", errors="replace"))
    assert m, "Could not parse rust native-static-libs"
    rust_native_libs = [tok for tok in shlex.split(m[-1].strip()) if tok != "-lSystem"]
    (work / "rust-native-libs.txt").write_text(" ".join(rust_native_libs) + "\n", encoding="utf-8")
    print(f"   rust native libs: {' '.join(rust_native_libs)}", flush=True)

    step("4. Compile C++ (pm4/compiler-shim/air-to-nir), ObjC++ (NativeAdrenoMetalV2) & PAC-rename Rust archive")
    renames = " ".join(f"--redefine-sym={s}=_nmb_pac_{s.lstrip('_')}" for s in PAC_IMPORTS)
    docker_build(work, sdk, f"""
cd /work
N=nm; M=mesa; B=build-mesa; o=objs; out=out
rm -rf "$o" "$out" pac && mkdir -p "$o" "$out" pac

CXX="/usr/lib/llvm-21/bin/clang++ -target {TARGET} -isysroot /sdk -std=c++20 -O3 -DNDEBUG -Wall -Wno-unused-function -fno-exceptions -fno-cxx-exceptions -fno-rtti -fvisibility-inlines-hidden"
INC="-I$N/schema/include -I$N/cpp/pm4-a740/include -I$N/cpp/pm4-a740/third_party/mesa-registers/generated -I$N/cpp/pm4-a8xx/include -I$N/cpp/pm4-a830/include"
printf '#define NM_ICELAND_BUILD_TAG "{nm_build_tag}"\n' > "$o/nm_build_tag.h"
AIR="-include $o/nm_build_tag.h -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DNM_AIR_HAS_MESA=1 -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1"
AIR="$AIR -I$N/cpp/air-to-nir/include -I$N/cpp/air-to-nir/src -isystem $M/include -isystem $M/src -isystem $M/src/compiler -isystem $M/src/compiler/nir -isystem $M/src/freedreno -isystem $M/src/freedreno/common -isystem $M/src/freedreno/ir3 -isystem $B/src -isystem $B/src/compiler -isystem $B/src/compiler/nir -isystem $B/src/freedreno/ir3 -isystem $B/src/freedreno/isa"

{{
  for f in $N/cpp/pm4-a740/src/*.cpp; do echo "$CXX $INC -c $f -o $o/pm4_$(basename "$f" .cpp).o"; done
  for f in $N/cpp/pm4-a8xx/src/*.cpp; do echo "$CXX $INC -c $f -o $o/pm4a8_$(basename "$f" .cpp).o"; done
  echo "$CXX $INC -c $N/cpp/pm4-a830/src/descriptors_a830.cpp -o $o/pm4a8_descriptors_a830.o"
  echo "$CXX $INC -I$N/cpp/compiler-shim/include -c $N/cpp/compiler-shim/src/compiler_shim.cpp -o $o/shim_compiler_shim.o"
  for f in mtlb_parser bitcode_reader air_metadata air_to_nir ir3_pipeline air_to_nir_cabi air_cache; do
    echo "$CXX $AIR -c $N/cpp/air-to-nir/src/$f.cpp -o $o/air_$f.o"
  done
  echo "/usr/lib/llvm-21/bin/clang -target {TARGET} -isysroot /sdk -O2 -c $N/objc/NativeAdrenoMetalV2/RustPacBoundary.c -o $o/pac.o"
  echo "/usr/lib/llvm-21/bin/clang++ -target {TARGET} -isysroot /sdk -std=c++20 -O3 -DNDEBUG -fobjc-arc -fno-exceptions -fno-cxx-exceptions -fno-objc-exceptions -fno-objc-arc-exceptions -fno-rtti -fvisibility-inlines-hidden -Wno-deprecated-declarations -I$N/schema/include -I$N/objc/NativeAdrenoMetalV2 -I$N/cpp/air-to-nir/include -I$N/cpp/pm4-a740/include -I$N/cpp/pm4-a740/third_party/mesa-registers/generated -I$N/cpp/pm4-a8xx/include -c $N/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm -o $o/nmv2.o"
}} | xargs -P {args.jobs} -I{{}} bash -c '{{}}' > cxx-build.log 2>&1 || {{ tail -80 cxx-build.log; exit 1; }}

rm -f libpm4_a740.a libair_to_nir.a
/usr/lib/llvm-21/bin/llvm-ar rcs libpm4_a740.a $o/pm4_*.o $o/pm4a8_*.o $o/shim_*.o
/usr/lib/llvm-21/bin/llvm-ar rcs libair_to_nir.a $o/air_*.o

rust_a=rust-target/arm64e-apple-darwin/release/libnative_metal_v2_ffi.a
/usr/lib/llvm-21/bin/llvm-objcopy {renames} "$rust_a" pac/libnative_metal_v2_ffi.a
/usr/lib/llvm-21/bin/llvm-nm --no-llvm-bc -u -j "$rust_a" | sort -u > $out/rust-imports-before.txt
/usr/lib/llvm-21/bin/llvm-nm --no-llvm-bc -u -j pac/libnative_metal_v2_ffi.a | sort -u > $out/rust-imports.txt
for s in {' '.join(PAC_IMPORTS)}; do
  w=${{s#_}}; w=${{w#_}}; w=${{w#_}}
  if grep -q -x -F -- "$s" $out/rust-imports.txt; then echo "ERROR unwrapped $s" >&2; exit 1; fi
  if grep -q -x -F -- "$s" $out/rust-imports-before.txt && ! grep -q -x -F -- "_nmb_pac_$w" $out/rust-imports.txt; then
    echo "ERROR unbound wrapper _nmb_pac_$w" >&2; exit 1
  fi
done
echo "PAC import wrappers bound: $(grep -c '^_nmb_pac_' $out/rust-imports.txt || true)"
""")

    step("5. Link arm64e Mach-O bundle via real Apple ld-classic (Darling)")
    mesa_ld_args = [f"/Volumes/SystemRoot/work/build-mesa/{l}" for l in MESA_LIBS]
    ld_args = [
        "/Volumes/SystemRoot/opt/apple/Library/Developer/CommandLineTools/usr/bin/ld-classic",
        "-arch", "arm64e",
        "-platform_version", "macos", "27.0", "26.1",
        "-syslibroot", "/Volumes/SystemRoot/sdk",
        "-bundle",
        "-undefined", "error",
        "-dead_strip",
        "-map", "/Volumes/SystemRoot/work/out/link.map",
        "-F/Volumes/SystemRoot/sdk/System/Library/PrivateFrameworks",
        "/Volumes/SystemRoot/work/objs/nmv2.o",
        "/Volumes/SystemRoot/work/objs/pac.o",
        "/Volumes/SystemRoot/work/libpm4_a740.a",
        "/Volumes/SystemRoot/work/libair_to_nir.a",
        "/Volumes/SystemRoot/work/pac/libnative_metal_v2_ffi.a",
        *mesa_ld_args,
        "-framework", "IOGPU",
        "-framework", "Metal",
        "-framework", "IOSurface",
        "-framework", "IOKit",
        "-framework", "Foundation",
        "-lz",
        *rust_native_libs,
        "-lobjc",
        "-lc++",
        "-lSystem",
        "-o", "/Volumes/SystemRoot/work/out/NMAdrenoMetal",
    ]
    clt_lib = "/Volumes/SystemRoot/opt/apple/Library/Developer/CommandLineTools/usr/lib"
    darling_cmd = f"DYLD_LIBRARY_PATH={clt_lib} exec {shlex.join(ld_args)}"
    run([
        "docker", "run", "--rm",
        "--platform", "linux/amd64",
        "--network", "none",
        "--cap-add", "SYS_ADMIN",
        "--cap-add", "SYS_PTRACE",
        "--security-opt", "seccomp=unconfined",
        "--security-opt", "apparmor=unconfined",
        "--ulimit", "nofile=524288:524288",
        "--tmpfs", f"/home/builder:rw,uid={os.getuid()},size=768m",
        "-v", f"{apple_tools}:/opt/apple:ro",
        "-v", f"{sdk}:/sdk:ro",
        "-v", f"{work}:/work",
        DARLING_IMAGE,
        "darling", "shell", "/bin/bash", "--noprofile", "--norc", "-c", darling_cmd,
    ])

    step("6. PAC indirect-branch rewrite, hygiene checks & 4 KiB ad-hoc signing")
    bin_path = work / "out/NMAdrenoMetal"
    map_path = work / "out/link.map"
    pac_out = subprocess.check_output(
        [sys.executable, str(pac_script), str(bin_path), str(map_path), "libnative_metal_v2_ffi.a"],
        text=True,
    )
    print("  ", pac_out.strip(), flush=True)
    assert ", 0 x30 left" in pac_out, f"PAC rewrite left x30 branches: {pac_out}"
    (work / "out/pac-rewrite.txt").write_text(pac_out, encoding="utf-8")

    # Hygiene checks via llvm-objdump / llvm-nm inside container
    docker_build(work, sdk, """
cd /work/out
/usr/lib/llvm-21/bin/llvm-objdump --macho --private-headers NMAdrenoMetal > mach-headers.txt
grep -q "minos 27.0" mach-headers.txt || { echo "ERROR minos != 27.0" >&2; exit 1; }
/usr/lib/llvm-21/bin/llvm-objdump --macho --dylibs-used NMAdrenoMetal > otool-L.txt
/usr/lib/llvm-21/bin/llvm-nm -m NMAdrenoMetal > nm-all.txt
! grep -qiE 'vulkan|libvk|turnip|llvm' otool-L.txt || { echo "ERROR forbidden dylib" >&2; exit 1; }
! grep -qE '(^|[ _])(vk[A-Z]|tu_|_tu_|LLVM)' nm-all.txt || { echo "ERROR forbidden symbol" >&2; exit 1; }
echo "A8XX entry points: $(grep -c 'nm_pm4_a8xx_' nm-all.txt || true)"
""")

    bundle = work / "out/NMAdrenoMetal.bundle"
    shutil.rmtree(bundle, ignore_errors=True)
    (bundle / "Contents/MacOS").mkdir(parents=True)
    shutil.move(str(bin_path), str(bundle / "Contents/MacOS/NMAdrenoMetal"))
    os.chmod(bundle / "Contents/MacOS/NMAdrenoMetal", 0o755)
    info = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": "NMAdrenoMetal",
        "CFBundleIdentifier": "org.iceland.NMAdrenoMetal",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "NMAdrenoMetal",
        "CFBundlePackageType": "BNDL",
        "CFBundleShortVersionString": "0.1.0",
        "CFBundleVersion": "1",
        "LSMinimumSystemVersion": "27.0",
        "MetalPluginClassName": "NMAdrenoMetalDevice",
        "MetalPluginName": "NMAdrenoMetal",
        "NSPrincipalClass": "NMAdrenoMetalDevice",
    }
    (bundle / "Contents/Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))

    run([
        str(rcodesign), "sign",
        "--config-file", "/dev/null",
        "--binary-identifier", "org.iceland.NMAdrenoMetal",
        str(bundle),
    ])

    exe = bundle / "Contents/MacOS/NMAdrenoMetal"
    digest = hashlib.sha256(exe.read_bytes()).hexdigest()
    (work / "out/sha256.txt").write_text(f"{digest}  NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal\n", encoding="utf-8")
    print(f"READY: {bundle} ({exe.stat().st_size} bytes, sha256={digest}, tag={nm_build_tag})", flush=True)

    if args.install:
        dst = ROOT / "build/baldur-fw/metal-addon/GPUBundles/NMAdrenoMetal.bundle"
        shutil.rmtree(dst, ignore_errors=True)
        shutil.copytree(bundle, dst)
        print(f"INSTALLED: {dst}", flush=True)


if __name__ == "__main__":
    main()
