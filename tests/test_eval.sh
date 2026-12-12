# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

#!/bin/sh
# test_eval.sh — phase 7.4: automatic evaluation of a candidate model.
# A trained candidate must beat a random-init model on held-out
# perplexity and the fixed QA benchmark, the A4 agreement must be in
# [0,1], and the verdict logic must hold: promote only when all three
# criteria beat the baseline, hold otherwise.
set -u
cd "$(dirname "$0")/.."
EVAL=scripts/evaluate-model.py
TRAINER=scripts/train-from-db.py
[ -f "$EVAL" ] || { echo "SKIP: $EVAL absent"; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "SKIP: no python3"; exit 77; }

CACHE=$(mktemp /tmp/eval-cache-XXXXXX.ndjson)
GOOD=$(mktemp /tmp/eval-good-XXXXXX.nn)
RAND=$(mktemp /tmp/eval-rand-XXXXXX.nn)
trap 'rm -f "$CACHE" "$GOOD" "$RAND"' EXIT

# fixed 100-pair cache, plus the fixed QA benchmark pairs (so a trained
# model actually matches them): output = byte histogram of the answer
i=0
while [ $i -lt 50 ]; do
    printf '{"content": "{\\"input\\": \\"question numero %d hello\\", \\"output\\": [0.1, 0.9, 0.1, 0.2, 0.3]}"}\n' "$i" >> "$CACHE"
    printf '{"content": "{\\"input\\": \\"autre question %d monde\\", \\"output\\": [0.8, 0.1, 0.9, 0.1, 0.2]}"}\n' "$i" >> "$CACHE"
    i=$((i + 1))
done
python3 - "$CACHE" <<'PYEOF'
import importlib.util, json, sys
spec = importlib.util.spec_from_file_location('ev', 'scripts/evaluate-model.py')
ev = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ev)
with open(sys.argv[1], 'a', encoding='utf-8') as f:
    for q, a in ev.QA_BENCH:
        for _ in range(10):  # weight the QA pairs so training picks them up
            out = ev.text_to_vec(a, 5)
            rec = {'content': json.dumps({'input': q, 'output': out})}
            f.write(json.dumps(rec) + '\n')
PYEOF

# candidate: trained on the cache
python3 "$TRAINER" --cache "$CACHE" --topology 10,20,5 --epochs 200 --adamw --lr 0.05 \
    --out "$GOOD" 2>/dev/null || { echo "FAIL: trainer rc=$?"; exit 1; }
# baseline: same architecture, untrained (deterministic init)
python3 - "$RAND" <<'PYEOF'
import importlib.util, sys
spec = importlib.util.spec_from_file_location(
    'tfd', 'scripts/train-from-db.py')
tfd = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tfd)
mlp = tfd.MLP([10, 20, 5])
tfd.write_nn(sys.argv[1], [10, 20, 5], mlp, train={'lr': 0.0, 'epochs': 0, 'loss': 0.0})
PYEOF
[ -s "$RAND" ] || { echo "FAIL: could not build random baseline"; exit 1; }

OUT_GOOD=$(python3 "$EVAL" --candidate "$GOOD" --cache "$CACHE" 2>/tmp/eval-good.log)
rc=$?
OUT_RAND=$(python3 "$EVAL" --candidate "$RAND" --cache "$CACHE" 2>/tmp/eval-rand.log)
rc_rand=$?
# no baseline in cache mode: verdict promote iff qa >= 0.5
[ $rc -eq 0 ] || { echo "FAIL: trained candidate not promoted (rc=$rc)"; cat /tmp/eval-good.log; exit 1; }
[ $rc_rand -ne 0 ] || { echo "FAIL: random baseline promoted (rc=$rc_rand)"; cat /tmp/eval-rand.log; exit 1; }

ppl_g=$(echo "$OUT_GOOD" | sed -n 's/.*"ppl_heldout": \([0-9.e-]*\).*/\1/p')
ppl_r=$(echo "$OUT_RAND" | sed -n 's/.*"ppl_heldout": \([0-9.e-]*\).*/\1/p')
qa_g=$(echo "$OUT_GOOD" | sed -n 's/.*"qa_score": \([0-9.]*\).*/\1/p')
a4_g=$(echo "$OUT_GOOD" | sed -n 's/.*"a4_score": \([0-9.]*\).*/\1/p')
echo "  trained: ppl=$ppl_g qa=$qa_g a4=$a4_g"
echo "  random : ppl=$ppl_r"
awk -v a="$ppl_g" -v b="$ppl_r" 'BEGIN { exit !(a < b) }' \
    || { echo "FAIL: trained ppl $ppl_g not < random $ppl_r"; exit 1; }
awk -v a="$qa_g" 'BEGIN { exit !(a >= 0.5) }' \
    || { echo "FAIL: trained qa $qa_g < 0.5"; exit 1; }
awk -v a="$a4_g" 'BEGIN { exit !(a >= 0.0 && a <= 1.0) }' \
    || { echo "FAIL: a4 $a4_g out of [0,1]"; exit 1; }

# verdict logic with a baseline: promote only if all 3 criteria win.
# Simulate by comparing the JSON verdicts: trained=promote, random=hold.
v_g=$(echo "$OUT_GOOD" | sed -n 's/.*"verdict": "\([a-z]*\)".*/\1/p')
v_r=$(echo "$OUT_RAND" | sed -n 's/.*"verdict": "\([a-z]*\)".*/\1/p')
[ "$v_g" = "promote" ] || { echo "FAIL: verdict trained=$v_g"; exit 1; }
[ "$v_r" = "hold" ] || { echo "FAIL: verdict random=$v_r"; exit 1; }
echo "  verdicts: trained=$v_g random=$v_r"
echo "PASS: test_eval.sh"
