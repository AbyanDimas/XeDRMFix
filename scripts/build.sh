#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
: "${LILU_REPO:?Set LILU_REPO to your Lilu checkout path}"
: "${MACKERNELSDK:?Set MACKERNELSDK to your MacKernelSDK checkout path}"

BUILD_DIR="$ROOT/build"
OBJ_DIR="$BUILD_DIR/obj"
KEXT_DIR="$BUILD_DIR/XeDRMFix.kext"
PRODUCT_NAME="XeDRMFix"
MODULE_VERSION="1.1.2"

rm -rf "$BUILD_DIR"
mkdir -p "$OBJ_DIR" "$KEXT_DIR/Contents/MacOS"

COMMON_FLAGS=(
  -arch x86_64
  -mmacosx-version-min=11.0
  -mkernel
  -DKERNEL
  -DKERNEL_PRIVATE
  -DDRIVER_PRIVATE
  -DAPPLE
  -DNeXT
  -DPRODUCT_NAME="$PRODUCT_NAME"
  -DMODULE_VERSION="$MODULE_VERSION"
  -I"$MACKERNELSDK/Headers"
  -I"$LILU_REPO/Lilu"
)

clang++ "${COMMON_FLAGS[@]}" -std=c++17 -fno-rtti -fno-exceptions -Os \
  -c "$LILU_REPO/Lilu/Library/plugin_start.cpp" -o "$OBJ_DIR/plugin_start.o"
clang++ "${COMMON_FLAGS[@]}" -std=c++17 -fno-rtti -fno-exceptions -Os \
  -c "$ROOT/src/XeDRMFix.cpp" -o "$OBJ_DIR/XeDRMFix.o"
clang "${COMMON_FLAGS[@]}" -Os \
  -c "$ROOT/src/kmod_info.c" -o "$OBJ_DIR/kmod_info.o"

ld -arch x86_64 -kext \
  -platform_version macos 11.0 11.0 \
  -L"$MACKERNELSDK/Library/universal" \
  -o "$KEXT_DIR/Contents/MacOS/$PRODUCT_NAME" \
  "$OBJ_DIR/plugin_start.o" \
  "$OBJ_DIR/XeDRMFix.o" \
  "$OBJ_DIR/kmod_info.o" \
  -lkmodc++ -lkmod

cp "$ROOT/resources/Info.plist" "$KEXT_DIR/Contents/Info.plist"
plutil -lint "$KEXT_DIR/Contents/Info.plist"

echo "=== Mach-O header ==="
otool -hv "$KEXT_DIR/Contents/MacOS/$PRODUCT_NAME"
echo "=== Load commands ==="
otool -l "$KEXT_DIR/Contents/MacOS/$PRODUCT_NAME" | grep -E "cmd |name |vmsize|filesize" | head -n 30

echo "=== Required kext entrypoints ==="
SYMS="$(nm "$KEXT_DIR/Contents/MacOS/$PRODUCT_NAME")"
for sym in _kmod_info __realmain __antimain __start __stop _XeDRMFix_kern_start _XeDRMFix_kern_stop; do
  printf '%s\n' "$SYMS" | awk '{print $NF}' | grep -Fx "$sym" >/dev/null || {
    echo "MISSING SYMBOL: $sym" >&2
    exit 1
  }
done
echo "All required symbols present."

echo "=== Undefined symbols diff vs HPCamFix.kext ==="
diff -u \
  <(nm -u /Users/abyan/HP-14s-dq5xxx-Hackintosh/EFI/OC/Kexts/HPCamFix.kext/Contents/MacOS/HPCamFix | sort) \
  <(nm -u "$KEXT_DIR/Contents/MacOS/$PRODUCT_NAME" | sort) || true

shasum -a 256 "$KEXT_DIR/Contents/MacOS/$PRODUCT_NAME"
