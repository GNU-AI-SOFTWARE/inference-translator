# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

#!/bin/sh
# test_train.sh — phase E2 + 7.3: the external trainer
# (scripts/train-from-db.py) learns from a synthetic cache; the loss
# must decrease monotonically on a fixed 100-pair set, the .nn must
# be well-formed (magic NEUR, version 5 + TRN5 trailer), incremental
# resume (--init) must keep decreasing the loss, and the --momentum /
# --adamw optimizers must behave.
set -u
cd "$(dirname "$0")/.."
TRAINER=scripts/train-from-db.py
[ -f "$TRAINER" ] || { echo "SKIP: $TRAINER absent"; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "SKIP: no python3"; exit 77; }

CACHE=$(mktemp /tmp/train-cache-XXXXXX.ndjson)
OUT=$(mktemp /tmp/train-model-XXXXXX.nn)
OUT2=$(mktemp /tmp/train-model2-XXXXXX.nn)
trap 'rm -f "$CACHE" "$OUT" "$OUT2"' EXIT

# fixed 100-pair set: input text -> output vector (size 5)
i=0
while [ $i -lt 50 ]; do
    printf '{"content": "{\\"input\\": \\"question numero %d hello\\", \\"output\\": [0.1, 0.9, 0.1, 0.2, 0.3]}"}\n' "$i" >> "$CACHE"
    printf '{"content": "{\\"input\\": \\"autre question %d monde\\", \\"output\\": [0.8, 0.1, 0.9, 0.1, 0.2]}"}\n' "$i" >> "$CACHE"
    i=$((i + 1))
done

LOG=$(mktemp /tmp/train-log-XXXXXX)
python3 "$TRAINER" --cache "$CACHE" --topology 10,20,5 --epochs 60 \
    --out "$OUT" 2>"$LOG"
rc=$?
[ $rc -ne 0 ] && { echo "FAIL: trainer rc=$rc"; cat "$LOG"; exit 1; }

# acceptance 7.3: monotone decrease of the logged mse on the fixed set
n_mse=$(grep -c 'mse=' "$LOG")
[ "$n_mse" -ge 5 ] || { echo "FAIL: only $n_mse logged epochs"; exit 1; }
grep -o 'mse=[0-9.]*' "$LOG" | cut -d= -f2 > "$LOG.mses"
awk 'NR > 1 && $1 > prev + 1e-9 { bad = 1 }
     { prev = $1 }
     END { exit bad }' "$LOG.mses" \
    || { echo "FAIL: mse not monotone:"; cat "$LOG.mses"; exit 1; }
first=$(head -1 "$LOG.mses"); last=$(tail -1 "$LOG.mses")
echo "  mse monotone over $n_mse logged epochs: $first -> $last"
awk -v a="$first" -v b="$last" 'BEGIN { exit !(b < a) }' \
    || { echo "FAIL: loss did not decrease ($first -> $last)"; exit 1; }

# .nn well-formed: magic 'NEUR' little-endian, version 5 (phase C2),
# plus the 48-byte 'TRN5' training trailer
magic=$(od -A n -t x1 -N 6 "$OUT" | tr -d ' \n')
[ "$magic" = "5255454e0500" ] || { echo "FAIL: bad .nn header: $magic"; exit 1; }
size=$(wc -c < "$OUT")
[ "$size" -gt 1000 ] || { echo "FAIL: .nn too small: $size"; exit 1; }
trailer=$(od -A n -t x1 -j $((size - 48)) -N 6 "$OUT" | tr -d ' \n')
[ "$trailer" = "544e52350100" ] \
    || { echo "FAIL: bad v5 trailer magic: $trailer"; exit 1; }
echo "  .nn OK: $size bytes, magic+version v5, TRN5 trailer"

# phase 7.3: incremental resume — first a short run (still far from
# converged), then resume from its .nn with --init: the loss must end
# strictly below the short run's final loss
OUT0=$(mktemp /tmp/train-model0-XXXXXX.nn)
LOG0=$(mktemp /tmp/train-log0-XXXXXX)
python3 "$TRAINER" --cache "$CACHE" --topology 10,20,5 --epochs 10 \
    --out "$OUT0" 2>"$LOG0" || { echo "FAIL: short run rc=$?"; cat "$LOG0"; exit 1; }
short_final=$(grep -o 'mse=[0-9.]*' "$LOG0" | tail -1 | cut -d= -f2)
LOG2=$(mktemp /tmp/train-log2-XXXXXX)
python3 "$TRAINER" --cache "$CACHE" --topology 10,20,5 --epochs 60 \
    --init "$OUT0" --adamw --lr 0.01 --out "$OUT2" 2>"$LOG2" \
    || { echo "FAIL: --init run rc=$?"; cat "$LOG2"; exit 1; }
last2=$(grep -o 'mse=[0-9.]*' "$LOG2" | tail -1 | cut -d= -f2)
echo "  incremental: short final=$short_final, resumed final=$last2"
awk -v a="$short_final" -v b="$last2" 'BEGIN { exit !(b < a) }' \
    || { echo "FAIL: --init resume did not improve ($short_final -> $last2)"; exit 1; }
grep -q 'opt=adamw' "$LOG2" || { echo "FAIL: adamw not logged"; exit 1; }
grep -q 'resumed weights' "$LOG2" || { echo "FAIL: no resume log"; exit 1; }
rm -f "$OUT0" "$LOG0"

# optimizers: momentum and adamw must also decrease the loss
for opt in "--momentum 0.9" "--adamw"; do
    LOGO=$(mktemp /tmp/train-logo-XXXXXX)
    python3 "$TRAINER" --cache "$CACHE" --topology 10,20,5 --epochs 30 \
        --lr 0.05 $opt --out "$OUT2" 2>"$LOGO" \
        || { echo "FAIL: run with $opt rc=$?"; cat "$LOGO"; exit 1; }
    f=$(grep -o 'mse=[0-9.]*' "$LOGO" | head -1 | cut -d= -f2)
    l=$(grep -o 'mse=[0-9.]*' "$LOGO" | tail -1 | cut -d= -f2)
    awk -v a="$f" -v b="$l" 'BEGIN { exit !(b < a) }' \
        || { echo "FAIL: $opt loss did not decrease ($f -> $l)"; exit 1; }
    echo "  opt [$opt]: mse $f -> $l"
    rm -f "$LOGO"
done
rm -f "$LOG" "$LOG2" "$LOG.mses"
echo "PASS: test_train.sh"
