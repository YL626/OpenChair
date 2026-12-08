#!/bin/sh
# OpenChair launcher (S10.4, #43/#45): the single place where the supervised
# application's command line is built. Used by systemd (ordinary deployment)
# and by the soak runner (tools/soak/ocsoak.py), so both run the same
# configuration.
#
#   openchair-run.sh ENVFILE
#
# ENVFILE is a shell fragment of KEY=value lines (see openchair.env.example).
# The launcher:
#   - validates the configuration (absolute paths, executable, input mode);
#   - creates the runtime, log and store directories if missing (mode 0700);
#   - takes an exclusive, non-blocking flock on OC_LOCK and keeps it on fd 9,
#     which the supervisor inherits through exec, so the lock is held for the
#     supervisor's whole lifetime (children close every fd >= 4, so they do
#     not inherit it). A second launch with the same OC_LOCK (systemd and a
#     soak, or two soaks) exits 75 without starting anything. oc_store itself
#     has no lock; this is the guard against two store owners.
#   - execs the supervisor (same PID: systemd's main PID and the runner's
#     child are the supervisor itself). No --lifetime-ms is ever passed:
#     the supervisor runs until SIGTERM (its maximum lifetime is 24 h, which
#     would end a 48 h soak).
set -eu

die() { echo "openchair-run: $*" >&2; exit 2; }

[ "$#" -eq 1 ] || die "usage: openchair-run.sh ENVFILE"
case "$1" in /*) ;; *) die "ENVFILE must be an absolute path" ;; esac
[ -r "$1" ] || die "cannot read $1"
# shellcheck disable=SC1090
. "$1"

for v in OC_EXE OC_INPUT OC_RUNTIME_DIR OC_LOG_DIR OC_STORE_DIR OC_LOCK; do
    eval "val=\${$v:-}"
    [ -n "$val" ] || die "$v is not set in $1"
done
for p in "$OC_EXE" "$OC_RUNTIME_DIR" "$OC_LOG_DIR" "$OC_STORE_DIR" "$OC_LOCK"; do
    case "$p" in /*) ;; *) die "not an absolute path: $p" ;; esac
done
[ -x "$OC_EXE" ] || die "not executable: $OC_EXE"
case "$OC_INPUT" in live|sim) ;; *) die "OC_INPUT must be live or sim" ;; esac
if [ -n "${OC_LIFETIME_MS:-}" ]; then die "OC_LIFETIME_MS is not supported (the supervisor stops on SIGTERM)"; fi

umask 077
mkdir -p "$OC_RUNTIME_DIR" "$OC_LOG_DIR" "$OC_STORE_DIR"

exec 9>>"$OC_LOCK"
if ! flock -n 9; then
    echo "openchair-run: another OpenChair instance holds $OC_LOCK; not starting" >&2
    exit 75
fi

set -- --role supervisor --input "$OC_INPUT" \
    --runtime-dir "$OC_RUNTIME_DIR" --log-dir "$OC_LOG_DIR" --store-dir "$OC_STORE_DIR" \
    --hb-log-ms "${OC_HB_LOG_MS:-60000}" --child-stat-ms "${OC_CHILD_STAT_MS:-60000}"
if [ "$OC_INPUT" = live ]; then
    set -- "$@" --i2c-dev "${OC_I2C_DEV:-/dev/i2c-1}"
fi
if [ -n "${OC_HEARTBEAT_MS:-}" ]; then
    set -- "$@" --heartbeat-ms "$OC_HEARTBEAT_MS"
fi
case "${OC_UI:-}" in
    "") ;;
    pitft|pitft3)
        # Stage 2C: the physical PiTFT (framebuffer + GPIO buttons). The supervisor
        # validates OC_UI_GPIO again and forwards both to every hub instance.
        case "${OC_UI_FB:-}" in /*) ;; *) die "OC_UI_FB must be an absolute path with OC_UI=$OC_UI" ;; esac
        [ -n "${OC_UI_GPIO:-}" ] || die "OC_UI_GPIO is required with OC_UI=$OC_UI"
        set -- "$@" --ui "$OC_UI" --ui-fb "$OC_UI_FB" --ui-gpio "$OC_UI_GPIO" ;;
    *)
        set -- "$@" --ui "$OC_UI" --ui-in "${OC_UI_IN:?OC_UI_IN required with OC_UI}" \
            --ui-out "${OC_UI_OUT:?OC_UI_OUT required with OC_UI}" ;;
esac
exec "$OC_EXE" "$@"
