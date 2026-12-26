#!/system/bin/sh
# LMKD-proof OoT Kokiri Forest benchmark runner (staged at /data/local/tmp/oot_runner.sh).
# Executes inside Shizuku uid=2000 shell domain, outside Termux's app cgroup.
# Usage: sh /data/local/tmp/oot_runner.sh <label> [override_env_file] [steady_secs] [max_wait_3d] [pan]

set -u

LABEL="${1:-run}"
OVR_FILE="${2:-}"
STEADY_SECS="${3:-35}"
MAX_WAIT_3D="${4:-90}"
PAN="${5:-0}"

PKG="dev.asterwake.android.opt"
ACT="${PKG}/.Launch"
TITLE_ID="0400486024DEC000"
ROOT="/storage/emulated/0/Download/asterwake_hotfix"
LOGS="${ROOT}/logs"
LATEST="${LOGS}/latest.log"
BOOT_LOG="${LOGS}/hotfix_boot.log"
HOTFIX_ENV="${ROOT}/hotfix.env"
ENV_BAK="/data/local/tmp/hotfix.env.bench_bak.$$"

OUT_LOG="${LOGS}/bench_${LABEL}.log"
OUT_BOOT="${LOGS}/bench_${LABEL}.boot.log"
OUT_CRASH="${LOGS}/bench_${LABEL}_crash.log"
OUT_DONE="${LOGS}/bench_${LABEL}.done"
OUT_STATUS="${LOGS}/bench_${LABEL}.status"

# OnePlus Pad 2 (3000x2120, 304.5 ppi, ROTATION_90) TouchControls default Nintendo A (Confirm) button center.
# Derived from TouchControls.java (scale=1.0, u=2.256, rFace=56.4 px). NEVER tap B (Cancel).
TAP_A_X=2912
TAP_A_Y=1649
# Right stick center for --pan slow horizontal camera stress swipes (rRight=121.8, m=31.6).
RSTICK_X=2847
RSTICK_Y=1967
RSTICK_R_X=2955
RSTICK_L_X=2739

STATUS="FAIL: interrupted"
ENV_SAVED=0

note() {
    echo "[oot_runner $(date '+%H:%M:%S')] $*" >> "$OUT_STATUS"
}

restore_env() {
    if [ "$ENV_SAVED" -eq 1 ] && [ -f "$ENV_BAK" ]; then
        cp "$ENV_BAK" "$HOTFIX_ENV"
        rm -f "$ENV_BAK"
        ENV_SAVED=0
    fi
}

cleanup() {
    am force-stop "$PKG" >/dev/null 2>&1 || true
    sleep 1
    if [ -f "$LATEST" ]; then
        cp "$LATEST" "$OUT_LOG" 2>/dev/null || true
    fi
    if [ -f "$BOOT_LOG" ]; then
        tail -n "+$((BOOT_START + 1))" "$BOOT_LOG" > "$OUT_BOOT" 2>/dev/null || true
    fi
    restore_env
    echo "$STATUS" > "$OUT_DONE"
    note "done: $STATUS"
    am start -n com.termux/.app.TermuxActivity >/dev/null 2>&1 || true
}

mkdir -p "$LOGS"
rm -f "$OUT_DONE" "$OUT_CRASH" "$OUT_STATUS" "$OUT_LOG" "$OUT_BOOT"
: > "$OUT_STATUS"

BOOT_START=0
if [ -f "$BOOT_LOG" ]; then
    BOOT_START=$(wc -l < "$BOOT_LOG" | tr -d ' ')
fi

trap cleanup EXIT

if [ -f "$LATEST" ]; then
    cp "$LATEST" "${LATEST}.prev" 2>/dev/null || true
fi
: > "$LATEST"

if [ -n "$OVR_FILE" ] && [ -f "$OVR_FILE" ]; then
    if [ -f "$HOTFIX_ENV" ]; then
        cp "$HOTFIX_ENV" "$ENV_BAK"
        ENV_SAVED=1
    fi
    {
        [ -f "$ENV_BAK" ] && cat "$ENV_BAK"
        echo ""
        cat "$OVR_FILE"
    } > "$HOTFIX_ENV"
    note "applied overrides from $OVR_FILE"
fi

# Make sure display is awake.
input keyevent 224 >/dev/null 2>&1 || true

am force-stop "$PKG" >/dev/null 2>&1 || true
logcat -b crash -c >/dev/null 2>&1 || true
note "launching ${ACT} title_id=${TITLE_ID}"
am start -n "$ACT" --es title_id "$TITLE_ID" >/dev/null 2>&1

# Helper: fail fast on crash or rollback.
check_health() {
    local elapsed="$1"
    if [ "$elapsed" -ge 5 ]; then
        local pid
        pid=$(pidof "${PKG}:game" 2>/dev/null || true)
        if [ -z "$pid" ]; then
            logcat -d -b crash -t 150 > "$OUT_CRASH" 2>&1 || true
            STATUS="FAIL: process died at ${elapsed}s"
            note "$STATUS"
            return 1
        fi
    fi
    if [ -f "$BOOT_LOG" ]; then
        local new_boot
        new_boot=$(tail -n "+$((BOOT_START + 1))" "$BOOT_LOG" 2>/dev/null || true)
        if echo "$new_boot" | grep -qE "auto-rollback triggered|Tier 3 skipped:.*is blocklisted|blocklisted sha256="; then
            STATUS="FAIL: hotfix rollback/blocklist triggered"
            note "$STATUS"
            return 1
        fi
    fi
    return 0
}

in_3d_scene() {
    [ -f "$LATEST" ] || return 1
    if grep -qE 'ndsr_intercept_hits=[1-9]' "$LATEST" 2>/dev/null; then
        return 0
    fi
    if grep -qE 'pace up to frame [0-9]+ \([^)]+\): .*, [1-9][0-9]{2,} draws;' "$LATEST" 2>/dev/null; then
        return 0
    fi
    return 1
}

# Phase 1: wait for prewarm completion ("prepare: the game goes on") or frame >= 5.
T0=$(date +%s)
READY=0
while true; do
    NOW=$(date +%s)
    ELAPSED=$((NOW - T0))
    check_health "$ELAPSED" || exit 1
    if [ -f "$LATEST" ] && grep -qE 'prepare: the game goes on|frame 30 presented cleanly|pace up to frame [5-9]|pace up to frame [1-9][0-9]' "$LATEST" 2>/dev/null; then
        READY=1
        note "game ready at ${ELAPSED}s"
        break
    fi
    if [ "$ELAPSED" -ge 60 ]; then
        note "ready timeout at ${ELAPSED}s; proceeding to A taps anyway"
        break
    fi
    sleep 1
done

# Give title screen a brief moment to accept input.
sleep 2

# Phase 2: tap Nintendo A (Confirm) every 2s until 3D Kokiri Forest renders (never press B).
T_A=$(date +%s)
PRESSES=0
MAX_PRESSES=20
ENTERED_3D=0
while [ "$PRESSES" -lt "$MAX_PRESSES" ]; do
    NOW=$(date +%s)
    ELAPSED=$((NOW - T0))
    check_health "$ELAPSED" || exit 1
    if in_3d_scene; then
        ENTERED_3D=1
        note "detected 3D Kokiri scene after ${PRESSES} A-press(es) at ${ELAPSED}s"
        break
    fi
    if [ "$((NOW - T_A))" -ge "$MAX_WAIT_3D" ]; then
        note "max_wait_3d=${MAX_WAIT_3D}s reached before 3D detected"
        break
    fi
    input tap "$TAP_A_X" "$TAP_A_Y" >/dev/null 2>&1 || true
    PRESSES=$((PRESSES + 1))
    note "tap A #${PRESSES} (${TAP_A_X},${TAP_A_Y}) at ${ELAPSED}s"
    sleep 2
done

if [ "$ENTERED_3D" -eq 0 ]; then
    # Wait up to 15s more in case the save is still finishing load after last A tap.
    for _ in $(seq 1 15); do
        NOW=$(date +%s)
        check_health "$((NOW - T0))" || exit 1
        if in_3d_scene; then
            ENTERED_3D=1
            note "detected 3D Kokiri scene during post-tap wait"
            break
        fi
        sleep 1
    done
fi

if [ "$ENTERED_3D" -eq 0 ]; then
    STATUS="FAIL: did not enter 3D Kokiri scene after ${PRESSES} A presses"
    note "$STATUS"
    exit 1
fi

# Phase 3: collect steady Kokiri Forest telemetry.
# Static mode: 30-35s or >=300 3D frames (capped at 55s).
# Pan mode (PAN=1): full STEADY_SECS with slow repeatable right-stick swipes (capped at STEADY_SECS+25s).
F0=$(grep -oE 'pace up to frame [0-9]+' "$LATEST" 2>/dev/null | tail -n 1 | awk '{print $NF}')
[ -n "$F0" ] || F0=0
T_3D=$(date +%s)
PAN_DIR=1
note "collecting steady telemetry from frame ~${F0} for ${STEADY_SECS}s (pan=${PAN})"

while true; do
    NOW=$(date +%s)
    ELAPSED=$((NOW - T0))
    S_ELAPSED=$((NOW - T_3D))
    check_health "$ELAPSED" || exit 1
    FCUR=$(grep -oE 'pace up to frame [0-9]+' "$LATEST" 2>/dev/null | tail -n 1 | awk '{print $NF}')
    [ -n "$FCUR" ] || FCUR=0
    DFR=$((FCUR - F0))
    if [ "$PAN" -eq 1 ]; then
        if [ "$S_ELAPSED" -ge "$STEADY_SECS" ] || [ "$S_ELAPSED" -ge $((STEADY_SECS + 25)) ]; then
            note "pan capture complete: ${S_ELAPSED}s, +${DFR} frames (f=${FCUR})"
            break
        fi
        if [ "$PAN_DIR" -eq 1 ]; then
            input swipe "$RSTICK_X" "$RSTICK_Y" "$RSTICK_R_X" "$RSTICK_Y" 1500 >/dev/null 2>&1 || true
            PAN_DIR=0
        else
            input swipe "$RSTICK_X" "$RSTICK_Y" "$RSTICK_L_X" "$RSTICK_Y" 1500 >/dev/null 2>&1 || true
            PAN_DIR=1
        fi
        sleep 0.5
    else
        if [ "$S_ELAPSED" -ge "$STEADY_SECS" ] || [ "$DFR" -ge 300 ] || [ "$S_ELAPSED" -ge 55 ]; then
            note "steady capture complete: ${S_ELAPSED}s, +${DFR} frames (f=${FCUR})"
            break
        fi
        sleep 2
    fi
done

STATUS="OK"
exit 0
