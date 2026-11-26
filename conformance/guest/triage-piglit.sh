#!/bin/sh
# triage-piglit.sh RESULTS.tsv OUTDIR [JOBS]: the piglit tests of an in-guest run (conformance/guest/run-piglit.py results.tsv) that did not pass, re-run on the host
# directly (Zink/lavapipe) and through gpud (the console route, --inplace), then the classification: console fail + host pass in both = ours-only (the console's
# RADV/PS5 stack, virgl on it); console fail + host pass only directly = gpud-only; failing on the host too = host-also.  RESULTS.tsv and OUTDIR inside the repo.
# Result: OUTDIR/{direct,gpud}/results.tsv, OUTDIR/ours.txt (console-only failures with the console's detail), OUTDIR/failed.txt
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
R=$1; O=$2; J=${3:-8}
mkdir -p "$O"
awk -F'\t' '$2!="Pass" && $2!="QualityWarning" && $2!="NotSupported" && $2!="Skip" {print $1}' "$R" > "$O/failed.txt"
echo "piglit: $(wc -l < "$O/failed.txt") non-passing tests on the console"
[ -s "$O/failed.txt" ] || exit 0
sh "$ROOT/conformance/piglit_list.sh" quick > "$O/quick.tsv"
python3 - "$O/failed.txt" "$O/quick.tsv" "$O/list.tsv" <<'PY'
import sys
want = set(l.rstrip('\n') for l in open(sys.argv[1]))
with open(sys.argv[3], 'w') as f:
    for l in open(sys.argv[2]):
        if l.split('\t', 1)[0] in want:
            f.write(l)
PY
echo "host list: $(wc -l < "$O/list.tsv") of those tests exist in the host's quick profile"
GPUD_HOST=${GPUD_HOST:-$ROOT/build/gpud/host-virgl-lf/gpud-host}; export GPUD_HOST
"$ROOT/env/run" python3 "$ROOT/conformance/piglit_run.py" gl-direct "$O/list.tsv" --jobs "$J" --timeout 60 --out "$O/direct" | tail -1
"$ROOT/env/run" env GPUD_HOST="$GPUD_HOST" python3 "$ROOT/conformance/piglit_run.py" gl-gpud "$O/list.tsv" --jobs "$J" --timeout 60 --inplace --out "$O/gpud" | tail -1
python3 - "$R" "$O" <<'PY'
import sys
OK = {'Pass', 'QualityWarning', 'NotSupported', 'Skip'}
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
    d, g = direct.get(c, ('NotInHostProfile', ''))[0], gpud.get(c, ('NotInHostProfile', ''))[0]
    k = 'ours-only' if d in OK and g in OK else 'gpud-only' if d in OK else 'host-also' if d != 'NotInHostProfile' else 'not-on-host'
    cls[k] = cls.get(k, 0) + 1
    if k in ('ours-only', 'gpud-only'): out.write(f'{k}\t{c}\tconsole={s}: {det}\thost-direct={d} host-gpud={g}\n')
print(cls)
PY
echo "ours-only/gpud-only list: $O/ours.txt"
