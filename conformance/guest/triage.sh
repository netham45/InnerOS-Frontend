#!/bin/sh
# triage.sh SUITE RESULTS.tsv OUTDIR [JOBS] (RESULTS.tsv and OUTDIR inside the repo: env/run only mounts it): the cases of an in-guest dEQP run (conformance/guest/run-cts.py results.tsv) that did not pass, re-run on the host:
#   direct (Zink/lavapipe, no gpud) and through gpud (the console route), then conformance/compare.py: a case failing on the console but passing on the host
#   in BOTH is ours-only (the console's RADV/PS5 stack, Venus/virgl on it); failing on the host too = the host renderer's / a CTS expectation.
# SUITE: gles2 | gles3 | gles31 | vk.   Result: OUTDIR/{direct,gpud}/results.tsv, OUTDIR/ours.txt (every console-only failure with the console's detail), OUTDIR/failed.txt
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
S=$1; R=$2; O=$3; J=${4:-8}
mkdir -p "$O"
awk -F'\t' '$2!="Pass" && $2!="QualityWarning" && $2!="CompatibilityWarning" && $2!="NotSupported" && $2!="Waiver" {print $1}' "$R" > "$O/failed.txt"
echo "$S: $(wc -l < "$O/failed.txt") non-passing cases on the console"
[ -s "$O/failed.txt" ] || exit 0
case $S in vk) MD=vk-direct; MG=vk-gpud;; *) MD=gles-direct; MG=gles-gpud;; esac
GPUD_HOST=${GPUD_HOST:-$ROOT/build/gpud/host-virgl-lf/gpud-host}; export GPUD_HOST
"$ROOT/env/run" python3 "$ROOT/conformance/run.py" $MD $S --caselist "$O/failed.txt" --jobs "$J" --batch 50 --timeout 60 --out "$O/direct" | tail -1
"$ROOT/env/run" env GPUD_HOST="$GPUD_HOST" python3 "$ROOT/conformance/run.py" $MG $S --caselist "$O/failed.txt" --jobs "$J" --batch 50 --timeout 60 --out "$O/gpud" | tail -1
python3 - "$R" "$O" <<'PY'
import sys
OK = {'Pass', 'QualityWarning', 'CompatibilityWarning', 'NotSupported', 'Waiver'}
def load(p):
    d = {}
    for l in open(p):
        c, s, *x = l.rstrip('\n').split('\t')
        d[c] = (s, x[0] if x else '')
    return d
con, direct, gpud = load(sys.argv[1]), load(sys.argv[2] + '/direct/results.tsv'), load(sys.argv[2] + '/gpud/results.tsv')
out, cls = open(sys.argv[2] + '/ours.txt', 'w'), {}
for c, (s, det) in con.items():
    if s in OK: continue
    d, g = direct.get(c, ('Missing', ''))[0], gpud.get(c, ('Missing', ''))[0]
    k = 'ours-only' if d in OK and g in OK else 'gpud-only' if d in OK else 'host-also'
    cls[k] = cls.get(k, 0) + 1
    if k != 'host-also': out.write(f'{k}\t{c}\tconsole={s}: {det}\thost-direct={d} host-gpud={g}\n')
print(cls)
PY
echo "ours-only/gpud-only list: $O/ours.txt"
