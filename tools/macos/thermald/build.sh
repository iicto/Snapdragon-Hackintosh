#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build, sign, and optionally install x1e-thermald (universal arm64 + arm64e).
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_DIR="$DIR/build"
DO_INSTALL=0

if [ "${1:-}" = "--install" ]; then
  DO_INSTALL=1
elif [ -n "${1:-}" ]; then
  OUT_DIR="$1"
fi

mkdir -p "$OUT_DIR"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
COMMON=(
  -isysroot "$SDK"
  -mmacosx-version-min=14.0
  -fobjc-arc -O2 -Wall -Wextra -Werror
  -I"$DIR"
  -framework Foundation
  -framework CoreFoundation
)

xcrun clang -arch arm64  "${COMMON[@]}" "$DIR/x1e-thermald.m" -o "$OUT_DIR/x1e-thermald.arm64"
xcrun clang -arch arm64e "${COMMON[@]}" "$DIR/x1e-thermald.m" -o "$OUT_DIR/x1e-thermald.arm64e"
lipo -create "$OUT_DIR/x1e-thermald.arm64" "$OUT_DIR/x1e-thermald.arm64e" -output "$OUT_DIR/x1e-thermald"
rm -f "$OUT_DIR/x1e-thermald.arm64" "$OUT_DIR/x1e-thermald.arm64e"
chmod 755 "$OUT_DIR/x1e-thermald"
codesign --force --sign - "$OUT_DIR/x1e-thermald"
codesign --verify --strict "$OUT_DIR/x1e-thermald"
file "$OUT_DIR/x1e-thermald"
echo "Built & signed: $OUT_DIR/x1e-thermald"

if [ "$DO_INSTALL" -eq 1 ]; then
  [ "$(id -u)" -eq 0 ] || { echo "ERROR: --install requires sudo/root" >&2; exit 1; }
  install -d -m 755 /usr/local/libexec
  install -m 755 "$OUT_DIR/x1e-thermald" /usr/local/libexec/x1e-thermald
  install -m 644 "$DIR/com.x1e.thermald.plist" /Library/LaunchDaemons/com.x1e.thermald.plist
  chown root:wheel /usr/local/libexec/x1e-thermald /Library/LaunchDaemons/com.x1e.thermald.plist
  launchctl bootout system/com.x1e.thermald 2>/dev/null || true
  launchctl bootstrap system /Library/LaunchDaemons/com.x1e.thermald.plist
  echo "Installed & started: com.x1e.thermald"
fi
