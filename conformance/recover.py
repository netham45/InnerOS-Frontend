#!/usr/bin/env python3
"""recover.py OUT_DIR: rebuild OUT_DIR/results.jsonl from the per-batch qpa logs of an interrupted run.py run (a case that
began and never ended = Crash); run.py --resume then runs only what is missing."""
import json, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import run  # noqa: E402

out = Path(sys.argv[1])
res = {}
for q in sorted(out.glob('w*/b*.qpa')):
    done, open_case = run.parse_qpa(q)
    res.update(done)
    if open_case and open_case not in done:
        res[open_case] = ('Crash', 'recovered: began, never ended')
with open(out / 'results.jsonl', 'w') as f:
    for c, v in res.items():
        f.write(json.dumps([c, v[0], v[1]]) + '\n')
print(len(res), 'cases recovered')
