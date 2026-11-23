#!/bin/sh
# run-superposition.sh [WIDTHxHEIGHT] [LOGFILE] [BINDIR] [low|high]: one complete Unigine Superposition benchmark pass in the stock guest, and its score.
#
# Run from the desktop session (DISPLAY :0 when not set), e.g. over ssh:  sh run-superposition.sh 1280x720 /home/ubuntu/sp.log
# Why it looks like this: without -batch the app plays the benchmark, prints only "Benchmark stopped" and quits (no score: the score
# screen is the GUI's). With -batch 1 it prints "Benchmark results:", the score and an opaque result blob on stdout and then stays up
# (it does not act on `quit` from stdin: the GUI launcher that normally runs it ends it). So this waits for the score line and then
# ends the app itself. Prints SUPERPOSITION_SCORE=<score> (also appended to the log); exit status 0 when a score was read, 1 when the
# app ended or reported 'Benchmark failed' without printing a score. The benchmark is -mode 0 (the whole sequence, once) with the Low preset spelled out the way
# superposition_cli does (-project_name Superposition -video_mode -1, -shaders_quality 0 -textures_quality 0 -dof 0 -motion_blur 0 -preset 0):
# without -video_mode -1 the window size is ignored (1600x900), without the quality flags the app runs 'Benchmark failed (incorrect
# settings)' at high settings and needs ~2.6x the GPU memory (R27: GL_OUT_OF_MEMORY, 'can't map vertices buffer'). Check the log for
# the settings lines 'render_shaders_quality 0 ... render_virtual_resolution 1280 720 ... Benchmark running' (identical to the R20-R25 runs).
# Windowed, no sound.  4th argument 'high' = the 1080p High preset (shaders 2, textures 2, run FULLSCREEN: the app prints 'Benchmark failed
# (incorrect settings)' for the High/Medium presets when windowed; host-verified to print 'Preset: 2 (High)', 'render_shaders_quality 2',
# 'render_virtual_resolution 1920 1080', 'Benchmark running' and no 'Benchmark failed'; use 1920x1080 with it, the guest's screen size).
set -u
RES=${1:-1280x720}
LOG=${2:-/home/ubuntu/sp.log}
BIN=${3:-/home/ubuntu/Superposition/bin}
case ${4:-low} in
low)  SHQ=0; TXQ=0; FS=0 ;;
high) SHQ=2; TXQ=2; FS=1 ;;
*) echo "preset must be low or high" >&2; exit 2 ;;
esac
W=${RES%x*}
H=${RES#*x}
[ -x "$BIN/superposition" ] || { echo "no $BIN/superposition" >&2; exit 2; }
: "${DISPLAY:=:0}"
export DISPLAY
: > "$LOG"
cd "$BIN" || exit 2
./superposition -sound 0 -video_app opengl -video_fullscreen "$FS" -project_name Superposition -video_mode -1 -video_width "$W" -video_height "$H" \
    -mode 0 -shaders_quality "$SHQ" -textures_quality "$TXQ" -dof 0 -motion_blur 0 -preset 0 -batch 1 \
    -console_command "world_load superposition/superposition" < /dev/null > "$LOG" 2>&1 &
APP=$!
# tail ends when the app does (--pid); the reader ends the app when it has the score
got=0
score=
tail -n +1 --pid="$APP" -f "$LOG" 2>/dev/null | {
    while IFS= read -r line; do
        case $line in
        "Benchmark failed"*) echo "$line" >&2; kill "$APP" 2>/dev/null; exit 1 ;;
        esac
        if [ "$got" = 0 ] && [ "$line" = "Benchmark results:" ]; then
            got=1
        elif [ "$got" = 1 ]; then
            printf 'SUPERPOSITION_SCORE=%s\n' "$line" | tee -a "$LOG"
            kill "$APP" 2>/dev/null
            exit 0
        fi
    done
    exit 1
}
rc=$?
wait "$APP" 2>/dev/null
exit "$rc"
