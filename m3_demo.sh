#!/usr/bin/env bash
# M3 checkpoint demo: both sensors -> reader processes -> hub (Unix socket IPC) -> oc_store.
# Run after `make`. Logs go to m3-<mode>-<stamp>/ in the repo root.
#   ./m3_demo.sh            LIVE sensors on /dev/i2c-1 (the real demo)
#   ./m3_demo.sh sim        SIMULATED readings (rehearsal without hardware)
# Env: CAPTURE_MS (default 30000), CAPTURE_DIR (default ~/openchair-capture, on the SD card)
#
# Exit status (never 0 unless the capture itself succeeded):
#   0    hub and both readers exited 0, and the hub reported exactly one
#        CAPRESULT with verdict=PASS and the expected origin (LIVE for live,
#        SIMULATED for sim)
#   1    anything else after the processes were started: a process exited
#        nonzero, died, hung past its deadline, or CAPRESULT is missing,
#        duplicated, FAIL or of the wrong origin
#   2    bad arguments, missing build, or the run could not be set up
#   130  interrupted (SIGINT/SIGTERM/SIGHUP); children are stopped, no result
# The log directory is always kept, raw, with RESULT (the verdict and every
# exit status) and meta.txt (commit, host, settings). On failure it also gets
# dmesg-tail.txt when dmesg is readable.
set -u

usage() { echo "usage: $0 [live|sim]" >&2; exit 2; }
[ $# -le 1 ] || usage
MODE=${1:-live}
case "$MODE" in
    live) WANT_ORIGIN=LIVE ;;
    sim) WANT_ORIGIN=SIMULATED ;;
    *) usage ;;
esac

cd "$(dirname "$0")" || exit 2
B=./build/plain/openchair
[ -x "$B" ] || { echo "m3_demo: build first: make" >&2; exit 2; }
CAPTURE_MS=${CAPTURE_MS:-30000}
case "$CAPTURE_MS" in
    '' | *[!0-9]*) echo "m3_demo: CAPTURE_MS must be a number of milliseconds" >&2; exit 2 ;;
esac
CAP=${CAPTURE_DIR:-$HOME/openchair-capture}
LIFE=$((CAPTURE_MS + 8000))
HUB_DEADLINE_S=$((LIFE / 1000 + 20))   # the hub ends itself at LIFE; this is the hang guard
READER_GRACE_S=10                      # readers end 2 s before the hub; allow this after it
STAMP=$(date +%F-%H%M%S)
LOG=m3-$MODE-$STAMP
mkdir -p "$CAP" "$LOG" || { echo "m3_demo: cannot create $CAP or $LOG" >&2; exit 2; }
SESSION=$(od -An -N8 -tx8 /dev/urandom | tr -d ' \n')
[ ${#SESSION} -eq 16 ] || { echo "m3_demo: cannot read /dev/urandom" >&2; exit 2; }
RUN=$(mktemp -d) || { echo "m3_demo: mktemp failed" >&2; exit 2; }
chmod 700 "$RUN" || { rm -rf "$RUN"; exit 2; }

I2C=()
[ "$MODE" = live ] && I2C=(--i2c-dev /dev/i2c-1)

HUB='' LIGHT='' DIST=''
HUB_RC='' LIGHT_RC='' DIST_RC=''

{
    echo "start=$(date --iso-8601=seconds)"
    echo "mode=$MODE want_origin=$WANT_ORIGIN session=$SESSION"
    echo "capture_ms=$CAPTURE_MS lifetime_ms=$LIFE capture_dir=$CAP"
    echo "commit=$(git rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "dirty_files=$(git status --porcelain 2>/dev/null | wc -l)"
    echo "host=$(uname -a)"
} > "$LOG/meta.txt"

alive() { [ -n "$1" ] && kill -0 "$1" 2>/dev/null; }

# Stops every child that is still running: SIGTERM, up to 5 s, then SIGKILL.
stop_children() {
    local p pids=()
    for p in "$HUB" "$LIGHT" "$DIST"; do
        alive "$p" && pids+=("$p")
    done
    [ ${#pids[@]} -eq 0 ] && return 0
    kill -TERM "${pids[@]}" 2>/dev/null
    for _ in $(seq 50); do
        local any=0
        for p in "${pids[@]}"; do alive "$p" && any=1; done
        [ $any -eq 0 ] && break
        sleep 0.1
    done
    kill -KILL "${pids[@]}" 2>/dev/null
    wait "${pids[@]}" 2>/dev/null
    return 0
}

# Writes the RESULT file and prints it. $1 = exit code, rest = reasons.
finish() {
    local code=$1; shift
    if [ "$code" -ne 0 ] && command -v dmesg >/dev/null; then
        dmesg 2>/dev/null | tail -100 > "$LOG/dmesg-tail.txt" || rm -f "$LOG/dmesg-tail.txt"
        [ -s "$LOG/dmesg-tail.txt" ] || rm -f "$LOG/dmesg-tail.txt"
    fi
    {
        echo "end=$(date --iso-8601=seconds)"
        echo "hub_rc=${HUB_RC:-none} light_rc=${LIGHT_RC:-none} distance_rc=${DIST_RC:-none}"
        if [ "$code" -eq 0 ]; then
            echo "RESULT PASS exit=0"
        else
            local r
            for r in "$@"; do echo "reason: $r"; done
            echo "RESULT FAIL exit=$code"
        fi
    } > "$LOG/RESULT"
    echo "--- $LOG/RESULT"
    cat "$LOG/RESULT"
    echo "raw logs kept in $LOG/"
    exit "$code"
}

on_signal() {
    trap '' INT TERM HUP
    echo "m3_demo: interrupted by SIG$1; stopping children" >&2
    stop_children
    finish 130 "interrupted by SIG$1 before the capture finished: there is no capture result"
}
trap 'on_signal INT' INT
trap 'on_signal TERM' TERM
trap 'on_signal HUP' HUP
trap 'stop_children; rm -rf "$RUN"' EXIT

# Waits for pid $1 for at most $2 seconds and sets WAIT_RC to its exit
# status; a process still running then is killed and WAIT_RC is "timeout".
# Not for use in $(...): a subshell cannot wait for this shell's children.
wait_deadline() {
    local pid=$1 limit=$(( $2 * 10 )) i=0
    while alive "$pid" && [ $i -lt "$limit" ]; do
        sleep 0.1
        i=$((i + 1))
    done
    if alive "$pid"; then
        kill -KILL "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
        WAIT_RC=timeout
        return
    fi
    wait "$pid"
    WAIT_RC=$?
}

echo "mode=$MODE session=$SESSION capture_dir=$CAP logs=$LOG/"
"$B" --role hub --input "$MODE" --unsupervised-test --runtime-dir "$RUN" --session-id "$SESSION" \
     --light-instance 1 --distance-instance 1 \
     --capture-dir "$CAP" --capture-ms "$CAPTURE_MS" --lifetime-ms "$LIFE" \
     > "$LOG/hub.out" 2> "$LOG/hub.err" &
HUB=$!

# Start the readers only once the hub says READY (not after a fixed sleep).
for _ in $(seq 100); do
    grep -q '^READY ' "$LOG/hub.out" 2>/dev/null && break
    alive "$HUB" || break
    sleep 0.1
done
if ! grep -q '^READY ' "$LOG/hub.out" 2>/dev/null; then
    if alive "$HUB"; then
        stop_children
        HUB_RC=stopped
        finish 1 "hub did not report READY within 10 s (stopped)"
    fi
    wait "$HUB"; HUB_RC=$?
    finish 1 "hub exited before READY (exit $HUB_RC); see $LOG/hub.err"
fi

"$B" --role light --input "$MODE" "${I2C[@]}" --runtime-dir "$RUN" --session-id "$SESSION" \
     --instance 1 --lifetime-ms "$((LIFE - 2000))" > "$LOG/light.out" 2> "$LOG/light.err" &
LIGHT=$!
"$B" --role distance --input "$MODE" "${I2C[@]}" --runtime-dir "$RUN" --session-id "$SESSION" \
     --instance 1 --lifetime-ms "$((LIFE - 2000))" > "$LOG/distance.out" 2> "$LOG/distance.err" &
DIST=$!
echo "pids: hub=$HUB light=$LIGHT distance=$DIST  (kill -9 one of them to show fault handling;"
echo "      the run then exits nonzero, because the capture did not succeed)"

wait_deadline "$HUB" "$HUB_DEADLINE_S"; HUB_RC=$WAIT_RC
wait_deadline "$LIGHT" "$READER_GRACE_S"; LIGHT_RC=$WAIT_RC
wait_deadline "$DIST" "$READER_GRACE_S"; DIST_RC=$WAIT_RC

echo "--- exit: hub=$HUB_RC light=$LIGHT_RC distance=$DIST_RC"
grep -E '^(READY|STORE_RECOVER|CAPRESULT|CAPSRC|CAPRB)' "$LOG/hub.out" | cut -c1-220
grep -h '^SUMMARY' "$LOG/light.out" "$LOG/distance.out" | cut -c1-160

reasons=()
[ "$HUB_RC" = 0 ] || reasons+=("hub exit status $HUB_RC (see $LOG/hub.err)")
[ "$LIGHT_RC" = 0 ] || reasons+=("light reader exit status $LIGHT_RC (see $LOG/light.err)")
[ "$DIST_RC" = 0 ] || reasons+=("distance reader exit status $DIST_RC (see $LOG/distance.err)")
ncap=$(grep -c '^CAPRESULT ' "$LOG/hub.out")
if [ "$ncap" -ne 1 ]; then
    reasons+=("expected exactly one CAPRESULT line, found $ncap")
else
    cap=$(grep '^CAPRESULT ' "$LOG/hub.out")
    case " $cap " in
        *" verdict=PASS "*) ;;
        *) reasons+=("CAPRESULT verdict is not PASS: $(grep -o 'verdict=[^ ]*' <<< "$cap") $(grep -o 'flags=[^ ]*' <<< "$cap")") ;;
    esac
    case " $cap " in
        *" origin=$WANT_ORIGIN "*) ;;
        *) reasons+=("CAPRESULT origin is not $WANT_ORIGIN: $(grep -o 'origin=[^ ]*' <<< "$cap")") ;;
    esac
fi
for r in light distance; do
    grep -q '^SUMMARY' "$LOG/$r.out" || reasons+=("$r reader printed no SUMMARY")
done

if [ ${#reasons[@]} -eq 0 ]; then
    finish 0
fi
finish 1 "${reasons[@]}"
