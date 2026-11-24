#!/bin/sh
# run-all.sh [quick|full] [OUTROOT]: every suite of this bundle one after the other, one results dir per group (OUTROOT/<name>/results.tsv, summary.txt),
# each group bounded by a time limit; run again with the same OUTROOT to continue where a group stopped.  Run from /home/ubuntu/cts.
#   quick: a spread sample of each group, <= 20 min per group (GL <= 30 min).   full: every case, 1 h per group (the next run continues them).
set -u
cd "$(dirname "$0")"
MODE=${1:-quick}
OUT=${2:-$HOME/conf-out}
mkdir -p "$OUT"
run() {   # name suite list sample_quick
    n=$1; s=$2; l=$3; q=$4
    if [ "$MODE" = quick ]; then smp=$q; tl=1200; else smp=1; tl=3600; fi
    case $s in gles*) [ "$MODE" = quick ] && tl=1800;; esac
    echo "=== $n (suite $s, sample 1/$smp, limit ${tl}s) $(date +%T)"
    ./run-cts.py --suite "$s" --caselist "lists/$l.txt" --sample "$smp" --time-limit "$tl" --out "$OUT/$n" > "$OUT/$n.log" 2>&1
    tail -3 "$OUT/$n.log" | head -1
}
run gles2 gles2 gles2 4
run gles3 gles3 gles3 8
run gles31 gles31 gles31 8
run vk-api vk vk-api 20
run vk-memory vk vk-memory 4
run vk-synchronization vk vk-synchronization 20
run vk-image vk vk-image 20
run vk-texture vk vk-texture 5
run vk-pipeline vk vk-pipeline 40
run vk-renderpasses vk vk-renderpasses 15
run vk-draw vk vk-draw 8
run vk-compute vk vk-compute 15
run vk-query-pool vk vk-query-pool 4
run vk-ssbo vk vk-ssbo 4
run vk-ubo vk vk-ubo 4
run vk-robustness vk vk-robustness 20
echo "=== done $(date +%T)"; head -1 "$OUT"/*/summary.txt
