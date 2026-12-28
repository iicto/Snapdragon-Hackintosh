#!/bin/sh
# Wave 5B: macOS 27.3 (26C60) 关机/重启前快速卸载 FSKit/lifs 卷守护脚本
# 根治 launchd 关机阶段因 com.apple.fskit.{msdos,exfat,ntfs} 存活导致的 .shutdownStall 卡死。
# 说明：launchd 在关机时会并发向各守护进程与 fskitd 发送 SIGTERM，因此本脚本收到信号后立即同步落盘，
# 第 1 趟温和 umount、第 2 趟强制 umount -f；所有 FSKit 卷卸载完毕后清理空闲 fskit appex。
set -u
export PATH="/sbin:/usr/sbin:/bin:/usr/bin"
LOG="/private/var/log/x1e-shutdown-unmount.log"
SLEEP_PID=""

ts() { /bin/date "+%Y-%m-%d %H:%M:%S"; }
log() { echo "$(ts) $*" >> "$LOG" 2>/dev/null || true; }

cleanup_sleep() {
  if [ -n "$SLEEP_PID" ]; then
    /bin/kill "$SLEEP_PID" >/dev/null 2>&1 || true
    SLEEP_PID=""
  fi
}

# 逐行解析 /sbin/mount，筛选 /Volumes/ 下挂载选项包含 fskit 或 lifs 的挂载点（完整保留卷名空格）
list_fskit_mounts() {
  /sbin/mount | /usr/bin/awk '
    /\([^)]*(fskit|lifs)[^)]*\)$/ {
      i = index($0, " on /Volumes/");
      if (i > 0) {
        s = substr($0, i + 4);
        sub(/ \([^)]*\)$/, "", s);
        print s;
      }
    }'
}

is_mounted() {
  mp="$1"
  /sbin/mount | /usr/bin/awk -v target="$mp" '
    BEGIN { found = 0 }
    {
      i = index($0, " on /");
      if (i > 0) {
        s = substr($0, i + 4);
        sub(/ \([^)]*\)$/, "", s);
        if (s == target) { found = 1; exit 0; }
      }
    }
    END { exit (found ? 0 : 1) }'
}

do_unmount() {
  cleanup_sleep
  log "=== SIGTERM received ==="
  /bin/sync >/dev/null 2>&1 || true
  /usr/bin/pkill -TERM -f "MobileSoftwareUpdate.CleanupPreparePathService" >/dev/null 2>&1 || true

  for pass in 1 2; do
    for mp in /Volumes/EFI /Volumes/NO\ NAME /Volumes/tmp-mount-*; do
      if [ -d "$mp" ] && is_mounted "$mp"; then
        if [ "$pass" = "1" ]; then
          out=$(/sbin/umount "$mp" 2>&1)
          rc=$?
          log "pass=$pass umount $mp rc=$rc ${out:+msg=$out}"
        else
          out=$(/sbin/umount -f "$mp" 2>&1)
          rc=$?
          log "pass=$pass umount -f $mp rc=$rc ${out:+msg=$out}"
        fi
      fi
    done

    list_fskit_mounts | while IFS= read -r mp; do
      [ -n "$mp" ] || continue
      if [ "$pass" = "1" ]; then
        out=$(/sbin/umount "$mp" 2>&1)
        rc=$?
        log "pass=$pass umount-fskit $mp rc=$rc ${out:+msg=$out}"
      else
        out=$(/sbin/umount -f "$mp" 2>&1)
        rc=$?
        log "pass=$pass umount-fskit -f $mp rc=$rc ${out:+msg=$out}"
      fi
    done

    rem=$(list_fskit_mounts | /usr/bin/wc -l | /usr/bin/tr -d ' ')
    [ "$rem" = "0" ] && break
    /bin/sleep 0.2
  done

  rem=$(list_fskit_mounts | /usr/bin/wc -l | /usr/bin/tr -d ' ')
  log "fskit/lifs mounts remaining=$rem"
  if [ "$rem" = "0" ]; then
    /usr/bin/killall -9 com.apple.fskit.msdos com.apple.fskit.exfat com.apple.fskit.ntfs >/dev/null 2>&1 || true
    log "killed idle fskit appexes"
  fi
  /bin/sync >/dev/null 2>&1 || true
  log "=== done ==="
  exit 0
}

trap cleanup_sleep EXIT
trap do_unmount TERM INT HUP

while :; do
  /bin/sleep 3600 &
  SLEEP_PID=$!
  wait "$SLEEP_PID" || true
  SLEEP_PID=""
done
