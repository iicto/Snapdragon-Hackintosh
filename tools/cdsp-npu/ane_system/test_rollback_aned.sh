#!/usr/bin/env bash
# Host contract test for rollback-aned.sh and install-aned.sh (syntax + mock command order).
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"

bash -n "$DIR/rollback-aned.sh"
bash -n "$DIR/install-aned.sh"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
LOG="$TMP/calls.log"
mkdir -p "$TMP/bin"

cat > "$TMP/bin/sudo" <<'EOF'
#!/usr/bin/env bash
echo "sudo $*" >> "$MOCK_LOG"
cmd="$1"; shift
exec "$cmd" "$@"
EOF

cat > "$TMP/bin/sysctl" <<'EOF'
#!/usr/bin/env bash
echo "sysctl $*" >> "$MOCK_LOG"
if [ "${1:-}" = "-n" ] && [ "${2:-}" = "debug.x1e_ane_chipid" ]; then
    echo "1"
    exit 0
fi
exit 0
EOF

cat > "$TMP/bin/launchctl" <<'EOF'
#!/usr/bin/env bash
echo "launchctl $*" >> "$MOCK_LOG"
if [ "${1:-}" = "print" ]; then
    exit 1
fi
exit 0
EOF

cat > "$TMP/bin/rm" <<'EOF'
#!/usr/bin/env bash
echo "rm $*" >> "$MOCK_LOG"
exit 0
EOF

chmod +x "$TMP/bin/"*
MOCK_LOG="$LOG" PATH="$TMP/bin:$PATH" bash "$DIR/rollback-aned.sh"

grep -q 'sysctl -w debug.x1e_ane_chipid=0' "$LOG"
grep -q 'launchctl bootout system/com.x1e.aned' "$LOG"
grep -q 'launchctl disable system/com.x1e.aned' "$LOG"

# Verify ordering: chipid=0 before bootout, bootout before disable, disable before print
L_CHIP=$(grep -n 'sysctl -w debug.x1e_ane_chipid=0' "$LOG" | head -n1 | cut -d: -f1)
L_BOOTOUT=$(grep -n 'launchctl bootout system/com.x1e.aned' "$LOG" | head -n1 | cut -d: -f1)
L_DISABLE=$(grep -n 'launchctl disable system/com.x1e.aned' "$LOG" | head -n1 | cut -d: -f1)
L_PRINT=$(grep -n 'launchctl print system/com.x1e.aned' "$LOG" | head -n1 | cut -d: -f1)
[ "$L_CHIP" -lt "$L_BOOTOUT" ]
[ "$L_BOOTOUT" -lt "$L_DISABLE" ]
[ "$L_DISABLE" -lt "$L_PRINT" ]

# Verify install-aned.sh enables debug.x1e_ane_chipid=1 symmetrically
grep -q 'debug.x1e_ane_chipid=1' "$DIR/install-aned.sh"

echo "test_rollback_aned: all assertions passed"
