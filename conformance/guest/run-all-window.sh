#!/bin/sh
# run-all-window.sh [quick|full] [OUTROOT]: the GLES groups through REAL EGL WINDOW SURFACES on the desktop (DISPLAY :0, KWin composites the test windows, so
# the present/scanout path is exercised), the X11 builds deqp-gles{2,3,31}-x11.  Run from /home/ubuntu/cts inside the desktop session's X display
# (needs DISPLAY and access to it, e.g. over ssh with DISPLAY=:0 like run-superposition.sh).  Same resume/limits as run-all.sh.
set -u
cd "$(dirname "$0")"
MODE=${1:-quick}; OUT=${2:-$HOME/conf-out-window}; mkdir -p "$OUT"
export DISPLAY=${DISPLAY:-:0}
if [ "$MODE" = quick ]; then tl=1800; else tl=3600; fi
run() {   # name suite sample_quick
    n=$1; s=$2; q=$3
    if [ "$MODE" = quick ]; then smp=$q; else smp=1; fi
    echo "=== window-$n (suite $s, sample 1/$smp, limit ${tl}s) $(date +%T)"
    ./run-cts.py --suite "$s" --window --caselist "lists/$s.txt" --sample "$smp" --time-limit "$tl" --out "$OUT/$n" > "$OUT/$n.log" 2>&1
    head -1 "$OUT/$n/summary.txt"
}
run gles2 gles2 4
run gles3 gles3 8
run gles31 gles31 8
echo "=== done $(date +%T)"
