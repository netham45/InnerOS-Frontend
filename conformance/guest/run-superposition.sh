#!/bin/sh
# run-superposition.sh [WIDTHxHEIGHT] [LOGFILE] [BINDIR]: one complete Unigine Superposition benchmark pass in the stock guest, and its score.
#
# Run from the desktop session (DISPLAY :0 when not set), e.g. over ssh:  sh run-superposition.sh 1280x720 /home/ubuntu/sp.log
# Why it looks like this: without -batch the app plays the benchmark, prints only "Benchmark stopped" and quits (no score: the score
# screen is the GUI's). With -batch 1 it prints "Benchmark results:", the score and an opaque result blob on stdout and then stays up
# (it does not act on `quit` from stdin: the GUI launcher that normally runs it ends it). So this waits for the score line and then
# ends the app itself. Prints SUPERPOSITION_SCORE=<score> (also appended to the log); exit status 0 when a score was read, 1 when the
# app ended without printing one. The benchmark is -mode 0 (the whole sequence, once), -preset 0 (the Low preset the earlier runs used),
# windowed, no sound.
set -u
RES=${1:-1280x720}
LOG=${2:-/home/ubuntu/sp.log}
BIN=${3:-/home/ubuntu/Superposition/bin}
W=${RES%x*}
H=${RES#*x}
[ -x "$BIN/superposition" ] || { echo "no $BIN/superposition" >&2; exit 2; }
: "${DISPLAY:=:0}"
export DISPLAY
: > "$LOG"
cd "$BIN" || exit 2
./superposition -sound 0 -video_app opengl -video_fullscreen 0 -video_width "$W" -video_height "$H" -mode 0 -preset 0 -batch 1 \
    -console_command "world_load superposition/superposition" < /dev/null > "$LOG" 2>&1 &
APP=$!
# tail ends when the app does (--pid); the reader ends the app when it has the score
got=0
score=
tail -n +1 --pid="$APP" -f "$LOG" 2>/dev/null | {
    while IFS= read -r line; do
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
