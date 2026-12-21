#!/usr/bin/env bash
# 安全部署 Yoga Slim 7x (83ED) 阶段二音频推力解封内核（WSA8845 低音+3.0dB/高音0.0dB 独立硬件PA增益）
set -euo pipefail

[ "$(id -u)" = 0 ] || { echo "请使用 sudo 运行此脚本：sudo bash $0" >&2; exit 1; }

ROOT="/home/yy/Documents/Github/Snapdragon-Hackintosh"
SRC="$ROOT/build/efi"
ESP="/boot/efi"
DST="$ESP/EFI/UniXNU"
TAG="audio_pa_v2_$(date +%Y%m%d_%H%M%S)"
LOCAL_BK="$ROOT/build/esp-backup/UniXNU-$TAG"
EFI_BK="$ESP/OC_Backups/$TAG"

echo "==> [0/4] 清理残留半截目录并校验 ESP 剩余空间与 unixnu.toml 启动参数长度 (<= 1023 B)"
rm -rf "$ESP/OC_Backups/audio_pa_v2_20261221_070153"
df -h "$ESP"
python3 "$ROOT/tools/check-bootargs-len.py" "$DST/unixnu.toml"

echo "==> [1/4] 本地完整备份 $DST -> $LOCAL_BK (含完整 85 MiB kc-x1e.macho)"
mkdir -p "$LOCAL_BK"
cp -a "$DST/." "$LOCAL_BK/"
(cd "$LOCAL_BK" && sha256sum UniXNU.efi unixnu.toml Drivers/DarwinBoot.efi Payloads/* > SHA256SUMS)
echo "  [OK] 本地完整备份完成 ($(du -sh "$LOCAL_BK" | cut -f1))"

echo "==> [2/4] EFI 分区本盘轻量备份 -> $EFI_BK (位于 /EFI 之外，避免撑爆 ESP 容量)"
mkdir -p "$EFI_BK"
cp "$DST/unixnu.toml" "$DST/UniXNU.efi" "$DST/Payloads/kc-x1e.macho.adt" "$EFI_BK/"
cp "$LOCAL_BK/SHA256SUMS" "$EFI_BK/SHA256SUMS"
echo "  [OK] EFI 分区本盘轻量备份完成 ($(du -sh "$EFI_BK" | cut -f1))"

echo "==> [3/4] 部署新 kc-x1e.macho 与 kc-x1e.macho.adt (严格保留原 gpuaddon / trustcache / unixnu.toml)"
for f in kc-x1e.macho kc-x1e.macho.adt; do
  [ -s "$SRC/$f" ] || { echo "缺少构建产物: $SRC/$f" >&2; exit 1; }
  install -m 644 "$SRC/$f" "$DST/Payloads/$f"
done
find "$DST" -name "._*" -delete 2>/dev/null || true
sync

echo "==> [4/4] SHA-256 逐文件校验"
for f in kc-x1e.macho kc-x1e.macho.adt; do
  h1=$(sha256sum "$SRC/$f" | awk '{print $1}')
  h2=$(sha256sum "$DST/Payloads/$f" | awk '{print $1}')
  if [ "$h1" != "$h2" ]; then
    echo "ERROR: SHA-256 不一致: $f ($h1 != $h2)" >&2
    exit 1
  fi
  echo "  [OK] $f  $h2"
done
echo "  [KEEP] kc-x1e.macho.gpuaddon   $(sha256sum "$DST/Payloads/kc-x1e.macho.gpuaddon" | awk '{print $1}')"
echo "  [KEEP] kc-x1e.macho.trustcache $(sha256sum "$DST/Payloads/kc-x1e.macho.trustcache" | awk '{print $1}')"

echo ""
echo "==> 部署完成！如需立即重启进 macOS，请执行：sudo reboot"
echo "==> 如需一键回退旧版内核，请执行："
echo "    sudo cp -a \"$LOCAL_BK/Payloads/.\" \"$DST/Payloads/\" && sync"
