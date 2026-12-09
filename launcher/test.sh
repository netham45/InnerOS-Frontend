#!/bin/bash
# Requires the existing jailbreak, elfldr, and Payload Manager to be running.
set -euo pipefail
ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
MODE=${1:-compositor}
if [[ ( "$MODE" == --elf || "$MODE" == --diagnostic-elf || "$MODE" == --videoout-zc-probe ) && $# -eq 2 ]]; then
    PAYLOAD=$(realpath -- "$2")
    if [[ ! -f "$PAYLOAD" ]]; then
        echo "Missing payload: $PAYLOAD" >&2
        exit 1
    fi
elif [[ $# -gt 1 || ( "$MODE" != compositor && "$MODE" != --probe && "$MODE" != --videoout-zc-probe ) ]]; then
    echo "Usage: $0 [compositor|--probe|--videoout-zc-probe [VIDEOOUT_ZC_PROBE_ELF]|--elf BOUNDED_COMPOSITOR_ELF|--diagnostic-elf BOUNDED_DIAGNOSTIC_ELF]" >&2
    exit 2
fi
if [[ "$MODE" == --videoout-zc-probe ]]; then
    # Use the ordinary cross-build or downloaded release artifact. This
    # console runner does not rebuild the probe or touch the compositor.
    if [[ -z "${PAYLOAD:-}" ]]; then
        PAYLOAD="$ROOT/build/ps5/compositor-session/videoout-zc-probe.elf"
        if [[ ! -f "$PAYLOAD" ]]; then
            PAYLOAD="$ROOT/build/ps5/compositor/videoout-zc-probe.elf"
        fi
    fi
    if [[ ! -f "$PAYLOAD" ]]; then
        echo "Missing videoout-zc-probe.elf; pass the release artifact path explicitly." >&2
        exit 1
    fi
    echo "Observe HDMI: each candidate should show RED top-left, GREEN top-right, BLUE bottom-left, WHITE bottom-right."
    echo "Note the actual colours for each backing/layout; GetFlipStatus cannot read HDMI pixels."
    probe_log=$(mktemp)
    trap 'rm -f -- "$probe_log"' EXIT
    set +e
    "$0" --diagnostic-elf "$PAYLOAD" | tee "$probe_log"
    driver_rc=${PIPESTATUS[0]}
    set -e
    if (( driver_rc != 0 )) || ! grep -Fq 'videoout-zc RESULT exit=0' "$probe_log"; then
        echo "VideoOut probe did not complete safely; preserve its logs and obtain coordinator cleanup." >&2
        exit 1
    fi
    if [[ -t 0 ]]; then
        for backing in gpud-type12-direct venus-fd-shm; do
            for layout in linear-pitch3840 linear-pitch0 tiled; do
                read -r -p "HDMI observed for $backing/$layout (or 'not-displayed'): " observed
                printf 'videoout-zc backing=%s layout=%s observed_colour_order=%s source=operator\n' \
                    "$backing" "$layout" "$observed"
            done
        done
    else
        echo 'videoout-zc colour_order=VISUAL_UNVERIFIED reason=no-interactive-operator'
    fi
    exit 0
fi
processes=$("$ROOT/tools/ps5ctl" ps)
if [[ "$MODE" == --diagnostic-elf ]]; then
    diagnostic_seconds=${PS5WL_DIAGNOSTIC_SECONDS:-75}
    case "$processes" in
        *ps5wl-uninstall.elf*|*ps5wl-launch-probe*|*ps5wl-launch-diag*)
            echo "Existing cleanup/probe/diagnostic process detected; coordinator cleanup is required." >&2
            exit 1
            ;;
    esac
    # Build only the isolated driver; never rebuild/install assets or signal the resident installer.
    "$ROOT/env/run" make -C "$ROOT/launcher" ps5wl-launch-diag.elf DIAGNOSTIC="$PAYLOAD" DIAGNOSTIC_SECONDS="$diagnostic_seconds"
    "$ROOT/tools/ps5ctl" run "$ROOT/launcher/ps5wl-launch-diag.elf"
    driver_log=$(mktemp)
    timeout "$((diagnostic_seconds + 20))" "$ROOT/tools/ps5ctl" logs --port 9586 --retry 15 > "$driver_log" &
    observer=$!
    cleanup_diagnostic() {
        if [[ -n "${observer:-}" ]]; then
            kill "$observer" 2>/dev/null || true
            wait "$observer" 2>/dev/null || true
        fi
        rm -f -- "$driver_log"
    }
    trap cleanup_diagnostic EXIT
    set +e
    timeout "$diagnostic_seconds" "$ROOT/tools/ps5ctl" logs --port "${PS5WL_DIAGNOSTIC_LOG_PORT:-9530}" --retry 30
    result=$?
    wait "$observer"
    driver_result=$?
    observer=
    set -e
    cat "$driver_log"
    if [[ "$result" != 0 || "$driver_result" != 0 ]] ||
        ! grep -Fq "diagnostic result=0 child=" "$driver_log"; then
        echo "Diagnostic failed: body log status=$result driver log status=$driver_result; review results and obtain coordinator cleanup." >&2
        exit 1
    fi
    echo "Diagnostic log stream closed and child disappeared; resident installation was not changed. Review native test results above."
    exit 0
fi
case "$processes" in
    *ps5wl-install.elf*|*ps5wl-uninstall.elf*|*ps5wl-launch-probe*)
        echo "Existing launcher/test process detected; do not relaunch over a stuck session." >&2
        echo "Close the owned test app and stop its receipt-owned installer; see launcher/README.md lifecycle cleanup." >&2
        exit 1
        ;;
esac
"$ROOT/env/run" "$ROOT/deps/mesa/build.sh" tools
"$ROOT/env/run" "$ROOT/deps/mesa/build.sh" ps5
"$ROOT/env/run" "$ROOT/clients/build.sh" ps5
if [[ "$MODE" == --probe ]]; then
    "$ROOT/env/run" make -C "$ROOT/launcher" all PAYLOAD=ps5wl-launch-probe.elf
    LOG_PORT=9582
elif [[ "$MODE" == --elf ]]; then
    "$ROOT/env/run" make -C "$ROOT/launcher" all PAYLOAD="$PAYLOAD"
    LOG_PORT=9530
else
    "$ROOT/env/run" env PS5WL_TEST_SECONDS=60 "$ROOT/compositor/build.sh" ps5
    "$ROOT/env/run" make -C "$ROOT/launcher" all PAYLOAD="$ROOT/build/ps5/compositor/ps5wl"
    LOG_PORT=9530
fi
"$ROOT/tools/ps5ctl" run "$ROOT/launcher/ps5wl-install.elf"
# This observer is a host process; the trap never signals a console process.
timeout 80 "$ROOT/tools/ps5ctl" logs --port 9580 --retry 15 &
observer=$!
trap 'kill "$observer" 2>/dev/null || true; wait "$observer" 2>/dev/null || true' EXIT
# Registration is synchronous; allow its short service-initialization tail.
sleep 2
"$ROOT/tools/ps5ctl" run "$ROOT/launcher/ps5wl-launch-test.elf"
set +e
timeout 75 "$ROOT/tools/ps5ctl" logs --port "$LOG_PORT" --retry 15
result=$?
set -e
if [[ "$result" != 0 ]]; then
    echo "Payload log capture exited $result (124 means no EOF before 75 seconds)." >&2
    exit "$result"
fi
echo "Payload log stream closed. Review launcher/app results above; this does not prove icon activation or interactive rendering."
echo "The PS5 Wayland icon and resident installer remain available for the final integrated test."
