#!/usr/bin/env bash
# Launch the LMKD-proof OoT Kokiri Forest benchmark harness via rish (Shizuku uid=2000).
# Usage: ~/asterwake/scripts/oot_bench.sh --label <name> [--env <file>] [--res performance|medium] [--pan] [--steady <sec>] [--max-wait <sec>] [--baseline <log>]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="/storage/emulated/0/Download/asterwake_hotfix"
LOGS="${ROOT}/logs"
SCENE_RES_BASE="/storage/emulated/0/Android/data/dev.asterwake.android.opt/files/packs/0400486024DEC000/scene_res"
LABEL=""
OVR_ENV=""
RES=""
PAN=0
STEADY=35
MAX_WAIT=90
BASELINE="${ROOT}/k540p.log"

while [ $# -gt 0 ]; do
    case "$1" in
        --label) LABEL="$2"; shift 2 ;;
        --env) OVR_ENV="$2"; shift 2 ;;
        --res) RES="$2"; shift 2 ;;
        --pan) PAN=1; shift ;;
        --steady) STEADY="$2"; shift 2 ;;
        --max-wait) MAX_WAIT="$2"; shift 2 ;;
        --baseline) BASELINE="$2"; shift 2 ;;
        *) echo "Unknown arg: $1" >&2; exit 2 ;;
    esac
done

[ -n "$LABEL" ] || { echo "Usage: $0 --label <name> [--env <file>] [--res performance|medium] [--pan] [--steady <sec>] [--max-wait <sec>] [--baseline <log>]" >&2; exit 2; }
if [ -n "$RES" ] && [ "$RES" != "performance" ] && [ "$RES" != "medium" ]; then
    echo "Invalid --res '$RES' (expected performance or medium)" >&2; exit 2
fi

OUT_LOG="${LOGS}/bench_${LABEL}.log"
OUT_BOOT="${LOGS}/bench_${LABEL}.boot.log"
OUT_CRASH="${LOGS}/bench_${LABEL}_crash.log"
OUT_DONE="${LOGS}/bench_${LABEL}.done"
OUT_STATUS="${LOGS}/bench_${LABEL}.status"

# Stage latest oot_runner.sh into /data/local/tmp/ (uid=2000 domain).
TMP_OVR=""
if [ -n "$OVR_ENV" ] || [ -n "$RES" ]; then
    TMP_OVR="/data/local/tmp/oot_ovr_${LABEL}.env"
    {
        if [ -n "$OVR_ENV" ]; then
            [ -f "$OVR_ENV" ] || { echo "Override env file not found: $OVR_ENV" >&2; exit 2; }
            cat "$OVR_ENV"
            echo ""
        fi
        if [ -n "$RES" ]; then
            echo "DM_ROMFS_OVERLAY=${SCENE_RES_BASE}/${RES}"
        fi
    } | rish -c "cat > '$TMP_OVR'"
fi

rish -c "cat > /data/local/tmp/oot_runner.sh && chmod 755 /data/local/tmp/oot_runner.sh" < "${SCRIPT_DIR}/oot_runner.sh"
rm -f "$OUT_DONE" "$OUT_CRASH" "$OUT_STATUS" "$OUT_LOG" "$OUT_BOOT"

echo "[oot_bench] starting detached Shizuku runner for label='${LABEL}' (steady=${STEADY}s, pan=${PAN}, res=${RES:-default})..."
rish -c "nohup sh /data/local/tmp/oot_runner.sh '${LABEL}' '${TMP_OVR}' '${STEADY}' '${MAX_WAIT}' '${PAN}' >/dev/null 2>&1 &"

# Poll for .done (if Termux gets killed by LMKD, re-running with --label or checking OUT_DONE recovers the result).
MAX_POLL=220
WAITED=0
while [ ! -f "$OUT_DONE" ] && [ "$WAITED" -lt "$MAX_POLL" ]; do
    sleep 3
    WAITED=$((WAITED + 3))
done

if [ -n "$TMP_OVR" ]; then
    rish -c "rm -f '$TMP_OVR'" >/dev/null 2>&1 || true
fi

if [ ! -f "$OUT_DONE" ]; then
    echo "[oot_bench] TIMEOUT after ${MAX_POLL}s waiting for ${OUT_DONE}" >&2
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
