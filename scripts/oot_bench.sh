#!/usr/bin/env bash
# LMKD-proof OoT Kokiri Forest benchmark harness (runs oot_runner.sh directly via rish).
# Usage:
#   ~/asterwake/scripts/oot_bench.sh --label <name> [options]
# Options:
#   --env <file>          Extra hotfix.env override file for this run only
#   --res <preset>        scene_res overlay (360p|480p|540p|720p|medium|performance)
#   --uncapped            Bypass host 30 FPS cap & guest present interval (DM_FPS_LIMIT=0, DM_FPS_TARGET=60, DM_OOT_FPS_UNLOCK=1, DM_PRESENT_INTERVAL=display)
#   --pan                 Slow right-stick horizontal camera swipes
#   --stress              Continuous 360° camera + 5s backwards + A + B stress loop
#   --steady <sec>        Capture duration in seconds (default 40)
#   --cooldown <sec>      Thermal cooldown before launch (default 0)
#   --max-wait <sec>      Max wait for 3D scene after boot (default 90)
#   --baseline <log>      Optional baseline log for side-by-side comparison
#   --no-screen-guard     Do not adjust/restore screen brightness & stayon
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="/storage/emulated/0/Download/asterwake_hotfix"
LOGS="${ROOT}/logs"
SCENE_RES_BASE="/storage/emulated/0/Android/data/dev.asterwake.android.opt/files/packs/0400486024DEC000/scene_res"
LABEL=""
OVR_ENV=""
RES=""
UNCAPPED=0
MODE=0
STEADY=40
COOLDOWN=0
MAX_WAIT=90
BASELINE=""
SCREEN_GUARD=1

while [ $# -gt 0 ]; do
    case "$1" in
        --label) LABEL="$2"; shift 2 ;;
        --env) OVR_ENV="$2"; shift 2 ;;
        --res) RES="$2"; shift 2 ;;
        --uncapped) UNCAPPED=1; shift ;;
        --pan) MODE=1; shift ;;
        --stress) MODE=2; shift ;;
        --steady) STEADY="$2"; shift 2 ;;
        --cooldown) COOLDOWN="$2"; shift 2 ;;
        --max-wait) MAX_WAIT="$2"; shift 2 ;;
        --baseline) BASELINE="$2"; shift 2 ;;
        --no-screen-guard) SCREEN_GUARD=0; shift ;;
        *) echo "Unknown arg: $1" >&2; exit 2 ;;
    esac
done

[ -n "$LABEL" ] || { echo "Usage: $0 --label <name> [options]" >&2; exit 2; }
if [ -n "$RES" ]; then
    case "$RES" in
        360p|480p|540p|720p|720p-min|medium|performance) ;;
        *) echo "Invalid --res '$RES'" >&2; exit 2 ;;
    esac
fi

OUT_LOG="${LOGS}/bench_${LABEL}.log"
OUT_BOOT="${LOGS}/bench_${LABEL}.boot.log"
OUT_CRASH="${LOGS}/bench_${LABEL}_crash.log"
OUT_DONE="${LOGS}/bench_${LABEL}.done"
OUT_STATUS="${LOGS}/bench_${LABEL}.status"

ORIG_BRIGHT=""
ORIG_BMODE=""
ORIG_STAYON=""
GUARD_SET=0

restore_screen() {
    if [ "$GUARD_SET" -eq 1 ]; then
        rish -c "
            svc power stayon false >/dev/null 2>&1 || true
            [ -n '${ORIG_STAYON}' ] && settings put global stay_on_while_plugged_in '${ORIG_STAYON}' >/dev/null 2>&1 || true
            [ -n '${ORIG_BMODE}' ] && settings put system screen_brightness_mode '${ORIG_BMODE}' >/dev/null 2>&1 || true
            [ -n '${ORIG_BRIGHT}' ] && settings put system screen_brightness '${ORIG_BRIGHT}' >/dev/null 2>&1 || true
        " >/dev/null 2>&1 || true
        GUARD_SET=0
    fi
}

TMP_OVR=""
cleanup_local() {
    if [ -n "$TMP_OVR" ]; then
        rish -c "rm -f '$TMP_OVR'" >/dev/null 2>&1 || true
    fi
    restore_screen
}
trap cleanup_local EXIT

if [ "$COOLDOWN" -gt 0 ]; then
    echo "[oot_bench] thermal cooldown ${COOLDOWN}s..."
    sleep "$COOLDOWN"
fi

if [ "$SCREEN_GUARD" -eq 1 ]; then
    ORIG_BRIGHT="$(rish -c "settings get system screen_brightness" 2>/dev/null | tr -d '\r' || true)"
    ORIG_BMODE="$(rish -c "settings get system screen_brightness_mode" 2>/dev/null | tr -d '\r' || true)"
    ORIG_STAYON="$(rish -c "settings get global stay_on_while_plugged_in" 2>/dev/null | tr -d '\r' || true)"
    TARGET_BRIGHT=15
    if [ -n "$ORIG_BRIGHT" ] && [ "$ORIG_BRIGHT" -lt 15 ] 2>/dev/null; then
        TARGET_BRIGHT="$ORIG_BRIGHT"
    fi
    rish -c "
        svc power stayon true >/dev/null 2>&1 || true
        settings put system screen_brightness_mode 0 >/dev/null 2>&1 || true
        settings put system screen_brightness '${TARGET_BRIGHT}' >/dev/null 2>&1 || true
    " >/dev/null 2>&1 || true
    GUARD_SET=1
fi

if [ -n "$OVR_ENV" ] || [ -n "$RES" ] || [ "$UNCAPPED" -eq 1 ]; then
    TMP_OVR="/data/local/tmp/oot_ovr_${LABEL}.env"
    {
        if [ -n "$OVR_ENV" ]; then
            [ -f "$OVR_ENV" ] || { echo "Override env file not found: $OVR_ENV" >&2; exit 2; }
            cat "$OVR_ENV"
            echo ""
        fi
        if [ "$UNCAPPED" -eq 1 ]; then
            echo "DM_FPS_LIMIT=0"
            echo "DM_FPS_TARGET=60"
            echo "DM_OOT_FPS_UNLOCK=1"
            echo "DM_PRESENT_INTERVAL=display"
        fi
        if [ -n "$RES" ]; then
            echo "DM_ROMFS_OVERLAY=${SCENE_RES_BASE}/${RES}"
        fi
    } | rish -c "cat > '$TMP_OVR'"
fi

rish -c "cat > /data/local/tmp/oot_runner.sh && chmod 755 /data/local/tmp/oot_runner.sh" < "${SCRIPT_DIR}/oot_runner.sh"
rm -f "$OUT_DONE" "$OUT_CRASH" "$OUT_STATUS" "$OUT_LOG" "$OUT_BOOT"

echo "[oot_bench] running label='${LABEL}' (steady=${STEADY}s, mode=${MODE}, uncapped=${UNCAPPED}, res=${RES:-default})..."
# Run directly inside rish (no nohup & child killed on PTY exit).
rish -c "sh /data/local/tmp/oot_runner.sh '${LABEL}' '${TMP_OVR}' '${STEADY}' '${MAX_WAIT}' '${MODE}'" || true

if [ ! -f "$OUT_DONE" ]; then
    echo "[oot_bench] ERROR: missing ${OUT_DONE}" >&2
    [ -f "$OUT_STATUS" ] && tail -n 20 "$OUT_STATUS" >&2
    exit 1
fi

RESULT="$(cat "$OUT_DONE")"
echo "[oot_bench] result: ${RESULT}"
[ -f "$OUT_STATUS" ] && echo "--- runner status ---" && cat "$OUT_STATUS"
[ -f "$OUT_CRASH" ] && [ -s "$OUT_CRASH" ] && echo "--- crash log (${OUT_CRASH}) ---" && head -n 60 "$OUT_CRASH"

if [ -f "$OUT_LOG" ] && [ -s "$OUT_LOG" ]; then
    echo ""
    if [ -n "$BASELINE" ] && [ -f "$BASELINE" ]; then
        python3 "${SCRIPT_DIR}/parse_oot_log.py" "$BASELINE" "$OUT_LOG" --boot-log "$OUT_BOOT"
    else
        python3 "${SCRIPT_DIR}/parse_oot_log.py" "$OUT_LOG" --boot-log "$OUT_BOOT"
    fi
fi

[ "$RESULT" = "OK" ]
