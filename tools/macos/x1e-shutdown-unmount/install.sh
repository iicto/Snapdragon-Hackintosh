#!/usr/bin/env bash
# 在 Yoga Slim 7x macOS 端安装并激活 com.x1e.shutdown-unmount 守护进程。
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
BIN="/usr/local/libexec/x1e-shutdown-unmount"
PLIST="/Library/LaunchDaemons/com.x1e.shutdown-unmount.plist"

sh -n "$DIR/x1e-shutdown-unmount.sh"
plutil -lint "$DIR/com.x1e.shutdown-unmount.plist" >/dev/null

sudo install -d -m 0755 /usr/local/libexec
sudo install -m 0755 -o root -g wheel "$DIR/x1e-shutdown-unmount.sh" "$BIN"
sudo install -m 0644 -o root -g wheel "$DIR/com.x1e.shutdown-unmount.plist" "$PLIST"

sudo launchctl bootout system/com.x1e.shutdown-unmount 2>/dev/null || true
sudo launchctl bootstrap system "$PLIST"
sudo launchctl print system/com.x1e.shutdown-unmount | grep -E "state =|pid =" | head -n 4
echo "X1E_SHUTDOWN_UNMOUNT_INSTALLED_OK"
