#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build, sign, and optionally install X1EVideoService.bundle (arm64e + arm64 universal)
# for Safari / Chrome 159+ hardware VPU33 decode via VTDecoderXPCService.
#
# Usage:
#   bash build.sh [out_dir]
#   sudo bash build.sh --install [install_root]
#     (default install_root is /Library/Video/Plug-Ins; for sealed/overlay System volume use /System/Library/Video/Plug-Ins)
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
NAME="X1EVideoService"
DO_INSTALL=0
OUT_DIR="$DIR/build"
INSTALL_ROOT="/Library/Video/Plug-Ins"

if [ "${1:-}" = "--install" ]; then
  DO_INSTALL=1
  if [ -n "${2:-}" ]; then
    INSTALL_ROOT="$2"
  fi
elif [ -n "${1:-}" ]; then
  OUT_DIR="$1"
fi

BUNDLE="$OUT_DIR/$NAME.bundle"
rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/MacOS"
cp "$DIR/Info.plist" "$BUNDLE/Contents/Info.plist"

SDK="$(xcrun --sdk macosx --show-sdk-path)"
COMMON=(
  -isysroot "$SDK"
  -mmacosx-version-min=14.0
  -std=c++17 -fno-exceptions -fno-rtti
  -Wall -Wextra -Werror -O2
  -bundle
  -framework VideoToolbox
  -framework CoreMedia
  -framework CoreFoundation
)

xcrun clang++ -arch arm64  "${COMMON[@]}" "$DIR/$NAME.cpp" -o "$OUT_DIR/$NAME.arm64"
xcrun clang++ -arch arm64e "${COMMON[@]}" "$DIR/$NAME.cpp" -o "$OUT_DIR/$NAME.arm64e"
lipo -create "$OUT_DIR/$NAME.arm64" "$OUT_DIR/$NAME.arm64e" -output "$BUNDLE/Contents/MacOS/$NAME"
rm -f "$OUT_DIR/$NAME.arm64" "$OUT_DIR/$NAME.arm64e"
chmod 755 "$BUNDLE/Contents/MacOS/$NAME"
codesign --force --sign - "$BUNDLE"
codesign --verify --strict "$BUNDLE"
file "$BUNDLE/Contents/MacOS/$NAME"
echo "Built & signed: $BUNDLE"

if [ "$DO_INSTALL" -eq 1 ]; then
  [ "$(id -u)" -eq 0 ] || { echo "ERROR: --install requires sudo/root" >&2; exit 1; }
  mkdir -p "$INSTALL_ROOT"
  rm -rf "$INSTALL_ROOT/$NAME.bundle"
  ditto "$BUNDLE" "$INSTALL_ROOT/$NAME.bundle"
  chown -R root:wheel "$INSTALL_ROOT/$NAME.bundle"
  echo "Installed: $INSTALL_ROOT/$NAME.bundle"
fi
