#!/system/bin/sh
# LMKD-proof OoT Kokiri Forest benchmark runner (staged at /data/local/tmp/oot_runner.sh).
# Executes inside Shizuku uid=2000 shell domain, outside Termux's app cgroup.
# Usage: sh /data/local/tmp/oot_runner.sh <label> [override_env_file] [steady_secs] [max_wait_3d] [mode]
#   mode: 0 = static, 1 = pan (slow right-stick swipes), 2 = stress (360° camera + 5s back + A + B)

set -u

LABEL="${1:-run}"
OVR_FILE="${2:-}"
STEADY_SECS="${3:-40}"
MAX_WAIT_3D="${4:-90}"
MODE="${5:-0}"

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

# OnePlus Pad 2 (3000x2120, density=420, 304.225x304.8 dpi, ROTATION_90, scale=1.0).
# Derived strictly from TouchControls.java (u=2.2556, d=2.2556, m=31.58, rStick=135.3, rRight=121.8, rFace=56.4).
LSTICK_X=167
LSTICK_Y=1649
LSTICK_DOWN_Y=1784
RSTICK_X=2847
RSTICK_Y=1967
RSTICK_R_X=2968
RSTICK_L_X=2726
TAP_A_X=2912
TAP_A_Y=1649
TAP_B_X=2819
TAP_B_Y=1742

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
    # Release any possibly held touch events.
    input motionevent UP "$RSTICK_R_X" "$RSTICK_Y" >/dev/null 2>&1 || true
    input motionevent UP "$LSTICK_X" "$LSTICK_DOWN_Y" >/dev/null 2>&1 || true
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
note "launching ${ACT} title_id=${TITLE_ID} mode=${MODE} steady=${STEADY_SECS}s"
am start -n "$ACT" --es title_id "$TITLE_ID" >/dev/null 2>&1

check_health() {
    local elapsed="$1"
    if [ "$elapsed" -ge 5 ]; then
        local pid
        pid=$(pidof "${PKG}:game" 2>/dev/null || true)
        if [ -z "$pid" ]; then
            logcat -d -b crash -t 150 > "$OUT_CRASH" 2>&1 || true
            if [ -f "$LATEST" ] && grep -qE 'GPU hang:|device is lost' "$LATEST" 2>/dev/null; then
                STATUS="FAIL: GPU hang (device lost) at ${elapsed}s"
            else
                STATUS="FAIL: process died at ${elapsed}s"
            fi
            note "$STATUS"
            return 1
        fi
    fi
    if [ -f "$LATEST" ] && grep -qE 'GPU hang: a command buffer slot wait returned -4|received GPU hang: graceful exit' "$LATEST" 2>/dev/null; then
        STATUS="FAIL: GPU hang detected in log at ${elapsed}s"
        note "$STATUS"
        return 1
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

# Phase 1: wait for prewarm/boot or frame >= 5.
T0=$(date +%s)
while true; do
    NOW=$(date +%s)
    ELAPSED=$((NOW - T0))
    check_health "$ELAPSED" || exit 1
    if [ -f "$LATEST" ] && grep -qE 'prepare: the game goes on|prepare: no boot hold|frame 30 presented cleanly|pace up to frame [5-9]|pace up to frame [1-9][0-9]' "$LATEST" 2>/dev/null; then
        note "game ready at ${ELAPSED}s"
        break
    fi
    if [ "$ELAPSED" -ge 60 ]; then
        note "ready timeout at ${ELAPSED}s; proceeding to A taps anyway"
        break
    fi
    sleep 1
done

sleep 2

# Phase 2: tap Nintendo A (Confirm) every 2s until 3D Kokiri Forest renders.
# STRICTLY NEVER tap B in menu phase.
T_A=$(date +%s)
PRESSES=0
MAX_PRESSES=25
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

# Phase 3: telemetry capture.
F0=$(grep -oE 'pace up to frame [0-9]+' "$LATEST" 2>/dev/null | tail -n 1 | awk '{print $NF}')
[ -n "$F0" ] || F0=0
T_3D=$(date +%s)
PAN_DIR=1
CYCLE=0
note "collecting telemetry from frame ~${F0} for ${STEADY_SECS}s (mode=${MODE})"

while true; do
    NOW=$(date +%s)
    ELAPSED=$((NOW - T0))
    S_ELAPSED=$((NOW - T_3D))
    check_health "$ELAPSED" || exit 1
    FCUR=$(grep -oE 'pace up to frame [0-9]+' "$LATEST" 2>/dev/null | tail -n 1 | awk '{print $NF}')
    [ -n "$FCUR" ] || FCUR=0
    DFR=$((FCUR - F0))

    if [ "$MODE" -eq 2 ]; then
        if [ "$S_ELAPSED" -ge "$STEADY_SECS" ]; then
            note "stress capture complete: ${S_ELAPSED}s, +${DFR} frames (f=${FCUR}), cycles=${CYCLE}"
            break
        fi
        CYCLE=$((CYCLE + 1))
        # 1. Rotate camera 360° (right stick center -> right edge, hold 2.2s)
        input motionevent DOWN "$RSTICK_X" "$RSTICK_Y" >/dev/null 2>&1 || true
        input motionevent MOVE "$RSTICK_R_X" "$RSTICK_Y" >/dev/null 2>&1 || true
        sleep 2.2
        input motionevent UP "$RSTICK_R_X" "$RSTICK_Y" >/dev/null 2>&1 || true
        check_health "$(( $(date +%s) - T0 ))" || exit 1
        [ "$(( $(date +%s) - T_3D ))" -ge "$STEADY_SECS" ] && { note "stress capture complete mid-cycle ${CYCLE}"; break; }

        # 2. Move backwards for 5 seconds (left stick center -> straight down, hold 5s)
        input motionevent DOWN "$LSTICK_X" "$LSTICK_Y" >/dev/null 2>&1 || true
        input motionevent MOVE "$LSTICK_X" "$LSTICK_DOWN_Y" >/dev/null 2>&1 || true
        sleep 2.5
        check_health "$(( $(date +%s) - T0 ))" || exit 1
        sleep 2.5
        input motionevent UP "$LSTICK_X" "$LSTICK_DOWN_Y" >/dev/null 2>&1 || true
        check_health "$(( $(date +%s) - T0 ))" || exit 1

        # 3. Tap A (roll / context action)
        input tap "$TAP_A_X" "$TAP_A_Y" >/dev/null 2>&1 || true
        sleep 0.4

        # 4. Tap B (sword slash)
        input tap "$TAP_B_X" "$TAP_B_Y" >/dev/null 2>&1 || true
        sleep 0.4
    elif [ "$MODE" -eq 1 ]; then
        if [ "$S_ELAPSED" -ge "$STEADY_SECS" ]; then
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
        if [ "$S_ELAPSED" -ge "$STEADY_SECS" ]; then
            note "static capture complete: ${S_ELAPSED}s, +${DFR} frames (f=${FCUR})"
            break
        fi
        sleep 2
    fi
done

STATUS="OK"
exit 0
