#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Local macOS reproducible builder for Baldur's NMAdrenoMetal.bundle (Adreno 840, arm64e, macOS 27.0).
# Mirrors .github/workflows/build-nativemetal.yml and juniorWee/y700-gen5-macos tools/build-nm-bundle.sh.
#
# Usage:
#   bash tools/build-nativemetal.sh
#   NM_WORK=/tmp/baldur-nm bash tools/build-nativemetal.sh
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
W="${NM_WORK:-$ROOT/build/nm-work}"
PATCH_DIR="$ROOT/patches/nativemetal"

ICELAND_REPO="${ICELAND_REPO:-https://github.com/mzakamin-hub/iceland-gpu-userland.git}"
ICELAND_COMMIT="${ICELAND_COMMIT:-45cb1b60c373de3d0a68f5daa98062b6843d69bb}"
NM_REPO="${NM_REPO:-https://github.com/UniXNU/NativeMetal.git}"
NM_COMMIT="${NM_COMMIT:-e6fc48081f8ccf01c17d11fe4aabb98128549158}"
TARGET=arm64e-apple-macos27.0
RUST="${RUST:-1.98.0}"

MESA_OPTS="-Dbuildtype=release -Dgallium-drivers= -Dvulkan-drivers= -Dfreedreno-kmds= -Dplatforms= -Dglx=disabled
  -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled
  -Dxmlconfig=disabled -Dshader-cache=enabled -Dtools=freedreno -Dbuild-tests=false -Dvideo-codecs=
  -Dvulkan-layers= -Dzstd=disabled -Db_staticpic=true"
MESA_LIBS="src/freedreno/ir3/libfreedreno_ir3.a src/freedreno/isa/libir3encode.a src/freedreno/isa/libir3decode.a
  src/freedreno/common/libfreedreno_common.a src/compiler/nir/libnir.a src/compiler/isaspec/libisaspec.a
  src/compiler/libcompiler.a src/util/libmesa_util.a src/c11/impl/libmesa_util_c11.a
  src/util/libmesa_util_simd.a src/util/blake3/libblake3.a"

if [ "$(uname -s)" != "Darwin" ]; then
  echo "build-nativemetal.sh requires macOS with Xcode; on Linux trigger .github/workflows/build-nativemetal.yml instead." >&2
  exit 1
fi

SDK_PATH=$(xcrun --sdk macosx --show-sdk-path)
mkdir -p "$W"
cd "$W"

echo "== Fetching pinned sources =="
rm -rf iceland nm && mkdir -p iceland nm
git init -q iceland && git -C iceland fetch -q --depth 1 "$ICELAND_REPO" "$ICELAND_COMMIT" && git -C iceland checkout -q FETCH_HEAD
git init -q nm && git -C nm fetch -q --depth 1 "$NM_REPO" "$NM_COMMIT" && git -C nm checkout -q FETCH_HEAD
git -C nm -c user.name=ci -c user.email=ci@invalid -c commit.gpgsign=false am -q "$PWD/iceland/patches/nativemetal-nm"/*.patch

for p in "$PATCH_DIR"/*.patch; do
  [ -f "$p" ] || continue
  echo "baldur nm: $(basename "$p")"
  patch -s -d nm -p1 < "$p"
  if LC_ALL=C grep -Eq '^(\+\+\+|---)[[:space:]]+[^/]+/cpp/air-to-nir/' "$p"; then
    cp "$p" "iceland/patches/nativemetal-nm/9-baldur-${p##*/}"
  fi
done

ux=$(python3 -c "import json;print(json.load(open('iceland/pins/inputs.json'))['unixnu']['commit'])")
if [ ! -f "ux/$ux" ]; then
  rm -rf ux && git init -q ux && git -C ux fetch -q --depth 1 https://github.com/UniXNU/UniXNU "$ux"
  git -C ux checkout -q FETCH_HEAD -- scripts/rust-pac-rewrite.py && touch "ux/$ux"
fi

pin() { python3 -c "import json,sys;print(json.load(open('iceland/pins/inputs.json'))['mesa_nm'][sys.argv[1]])" "$1"; }
mesa_url=$(pin mirror); mesa_base=$(pin base); mesa_tree=$(pin tree)
if [ "$(git -C mesa rev-parse HEAD 2>/dev/null || true)" != "$mesa_base" ]; then
  rm -rf mesa && git init -q mesa && git -C mesa fetch -q --depth 1 "$mesa_url" "$mesa_base" && git -C mesa checkout -q FETCH_HEAD
fi
git -C mesa checkout -q -f HEAD && git -C mesa clean -qfd
[ "$(git -C mesa rev-parse 'HEAD^{tree}')" = "$mesa_tree" ]

for p in nm/patches/000*.patch; do patch -s -d mesa -p1 < "$p"; done
mkdir -p iceland/patches/mesa-iceland-nm
for p in "$PATCH_DIR"/mesa/*.patch; do
  [ -f "$p" ] || continue
  echo "baldur mesa: $(basename "$p")"
  patch -s -d mesa -p1 < "$p"
  cp "$p" "iceland/patches/mesa-iceland-nm/9-baldur-${p##*/}"
done

NM_BUILD_TAG=$(python3 iceland/scripts/nm-build-tag.py "$NM_COMMIT" iceland)
echo "Build tag: $NM_BUILD_TAG"

echo "== Building Mesa compiler static libs =="
[ -x /opt/homebrew/opt/bison/bin/bison ] && export PATH=/opt/homebrew/opt/bison/bin:$PATH
key=$(cat nm/patches/000*.patch "$PATCH_DIR"/mesa/*.patch <(echo "$MESA_OPTS $MESA_LIBS $TARGET $mesa_tree $(xcodebuild -version | tr -d '\n')") | shasum -a 256 | cut -c1-16)
if [ ! -f "build-mesa/.done-$key" ]; then
  cat > cross.ini <<EOF
[binaries]
c = ['xcrun', 'clang', '-target', '$TARGET', '-isysroot', '$SDK_PATH']
cpp = ['xcrun', 'clang++', '-target', '$TARGET', '-isysroot', '$SDK_PATH']
objc = ['xcrun', 'clang', '-target', '$TARGET', '-isysroot', '$SDK_PATH']
ar = ['xcrun', 'ar']
strip = ['xcrun', 'strip']
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'
EOF
  rm -rf build-mesa
  # shellcheck disable=SC2086
  meson setup build-mesa mesa --cross-file cross.ini $MESA_OPTS
  # shellcheck disable=SC2086
  ninja -C build-mesa $MESA_LIBS
  touch "build-mesa/.done-$key"
fi

echo "== Building Rust FFI staticlib =="
export RUSTC_BOOTSTRAP=1 MACOSX_DEPLOYMENT_TARGET=27.0
RUSTFLAGS="--print native-static-libs" cargo "+$RUST" build --manifest-path nm/Cargo.toml -p native-metal-v2-ffi \
  --target-dir "$W/nm/target" --release --target arm64e-apple-darwin -Z build-std=std,panic_unwind -v > rust-build.log 2>&1
sed -n 's/.*native-static-libs: //p' rust-build.log | tail -n 1 > rust-native-libs.txt

echo "== Building C++ / ObjC++ and linking =="
N=nm; M=mesa; B=build-mesa; o=objs; out=out
rm -rf "$o" "$out" pac && mkdir -p "$o" "$out" pac
cxx="xcrun clang++ -target $TARGET -isysroot $SDK_PATH -std=c++20 -O3 -DNDEBUG -Wall -Wno-unused-function -fno-exceptions -fno-cxx-exceptions -fno-rtti -fvisibility-inlines-hidden"
inc="-I$N/schema/include -I$N/cpp/pm4-a740/include -I$N/cpp/pm4-a740/third_party/mesa-registers/generated -I$N/cpp/pm4-a8xx/include -I$N/cpp/pm4-a830/include"
air="-DNM_ICELAND_BUILD_TAG=\"$NM_BUILD_TAG\" -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DNM_AIR_HAS_MESA=1 -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1 -I$N/cpp/air-to-nir/include -I$N/cpp/air-to-nir/src -isystem $M/include -isystem $M/src -isystem $M/src/compiler -isystem $M/src/compiler/nir -isystem $M/src/freedreno -isystem $M/src/freedreno/common -isystem $M/src/freedreno/ir3 -isystem $B/src -isystem $B/src/compiler -isystem $B/src/compiler/nir -isystem $B/src/freedreno/ir3 -isystem $B/src/freedreno/isa"
for f in $N/cpp/pm4-a740/src/*.cpp; do $cxx $inc -c "$f" -o "$o/pm4_$(basename "$f" .cpp).o"; done
for f in $N/cpp/pm4-a8xx/src/*.cpp; do $cxx $inc -c "$f" -o "$o/pm4a8_$(basename "$f" .cpp).o"; done
$cxx $inc -c $N/cpp/pm4-a830/src/descriptors_a830.cpp -o "$o/pm4a8_descriptors_a830.o"
$cxx $inc -I$N/cpp/compiler-shim/include -c $N/cpp/compiler-shim/src/compiler_shim.cpp -o "$o/shim_compiler_shim.o"
for f in mtlb_parser bitcode_reader air_metadata air_to_nir ir3_pipeline air_to_nir_cabi air_cache; do
  $cxx $air -c "$N/cpp/air-to-nir/src/$f.cpp" -o "$o/air_$f.o"
done
xcrun ar rcs libpm4_a740.a $o/pm4_*.o $o/pm4a8_*.o $o/shim_*.o
xcrun ar rcs libair_to_nir.a $o/air_*.o

xcrun clang -target $TARGET -isysroot "$SDK_PATH" -O2 -c $N/objc/NativeAdrenoMetalV2/RustPacBoundary.c -o "$o/pac.o"
xcrun clang++ -target $TARGET -isysroot "$SDK_PATH" -std=c++20 -O3 -DNDEBUG -fobjc-arc -fno-exceptions \
  -fno-cxx-exceptions -fno-objc-exceptions -fno-objc-arc-exceptions -fno-rtti -fvisibility-inlines-hidden \
  -fno-objc-msgsend-selector-stubs -Wno-deprecated-declarations \
  -I$N/schema/include -I$N/objc/NativeAdrenoMetalV2 -I$N/cpp/air-to-nir/include -I$N/cpp/pm4-a740/include \
  -I$N/cpp/pm4-a740/third_party/mesa-registers/generated -I$N/cpp/pm4-a8xx/include \
  -c $N/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm -o "$o/nmv2.o"

rust_a=$N/target/arm64e-apple-darwin/release/libnative_metal_v2_ffi.a
sysroot=$(rustup run "$RUST" rustc --print sysroot)
host=$(rustup run "$RUST" rustc -vV | sed -n 's/^host: //p')
objcopy="$sysroot/lib/rustlib/$host/bin/llvm-objcopy"
pac_imports="_pthread_create __tlv_atexit _atexit ___cxa_atexit __dyld_register_func_for_add_image __Unwind_Backtrace _dlsym"
renames=""
for s in $pac_imports; do w=${s#_}; w=${w#_}; w=${w#_}; renames="$renames --redefine-sym=$s=_nmb_pac_$w"; done
"$objcopy" $renames "$rust_a" pac/libnative_metal_v2_ffi.a

libs="libpm4_a740.a libair_to_nir.a pac/libnative_metal_v2_ffi.a"
for l in $MESA_LIBS; do libs="$libs $B/$l"; done
bin=$out/NMAdrenoMetal
# shellcheck disable=SC2046,SC2086
xcrun clang++ -target $TARGET -isysroot "$SDK_PATH" -bundle -Wl,-undefined,error -Wl,-dead_strip -Wl,-map,"$out/link.map" \
  -F"$SDK_PATH/System/Library/PrivateFrameworks" -framework IOGPU -framework Metal -framework IOSurface \
  -framework IOKit -framework Foundation -lz "$o/nmv2.o" "$o/pac.o" $libs $(cat rust-native-libs.txt) -o "$bin"

python3 ux/scripts/rust-pac-rewrite.py "$bin" "$out/link.map" libnative_metal_v2_ffi.a | tee "$out/pac-rewrite.txt"
grep -q ', 0 x30 left' "$out/pac-rewrite.txt"
bundle=$out/NMAdrenoMetal.bundle
mkdir -p "$bundle/Contents/MacOS" && mv "$bin" "$bundle/Contents/MacOS/NMAdrenoMetal"
cat > "$bundle/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleExecutable</key><string>NMAdrenoMetal</string>
  <key>CFBundleIdentifier</key><string>org.iceland.NMAdrenoMetal</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>NMAdrenoMetal</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
  <key>CFBundleShortVersionString</key><string>0.1.0</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSMinimumSystemVersion</key><string>27.0</string>
  <key>MetalPluginClassName</key><string>NMAdrenoMetalDevice</string>
  <key>MetalPluginName</key><string>NMAdrenoMetal</string>
  <key>NSPrincipalClass</key><string>NMAdrenoMetalDevice</string>
</dict>
</plist>
EOF
plutil -lint "$bundle/Contents/Info.plist"
codesign --force --sign - --pagesize 4096 "$bundle"
codesign --verify --strict "$bundle"
shasum -a 256 "$bundle/Contents/MacOS/NMAdrenoMetal" | tee "$out/sha256.txt"
echo "READY: $W/$bundle"
