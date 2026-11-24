#!/bin/sh
# run-piglit-all.sh [quick|full] [OUTROOT]: the piglit groups one after the other (fbo, pbo, buffers, texture, shader), one results dir each, each bounded by a time limit
# (quick: every 4th test, 20 min per group; full: every test, 1 h per group); run again with the same OUTROOT to continue.  Run from /home/ubuntu/piglit.
set -u
cd "$(dirname "$0")"
MODE=${1:-quick}; OUT=${2:-$HOME/piglit-out}; mkdir -p "$OUT"
if [ "$MODE" = quick ]; then S=4; TL=1200; else S=1; TL=3600; fi
for g in fbo pbo buffers texture shader; do
    echo "=== $g (sample 1/$S, limit ${TL}s) $(date +%T)"
    ./run-piglit.py --list lists/piglit-$g.tsv --sample "$S" --time-limit "$TL" --jobs 2 --out "$OUT/$g" > "$OUT/$g.log" 2>&1
    head -1 "$OUT/$g/summary.txt"
done
echo "=== done $(date +%T)"
