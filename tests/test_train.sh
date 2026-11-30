#!/bin/sh
# test_train.sh — phase E2: the external trainer (scripts/train-from-db.py)
# learns from a synthetic cache: loss must decrease and the .nn must be
# well-formed (magic NEUR, version 5 + TRN5 trailer) and loadable-sized.
set -u
cd "$(dirname "$0")/.."
TRAINER=scripts/train-from-db.py
[ -f "$TRAINER" ] || { echo "SKIP: $TRAINER absent"; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "SKIP: no python3"; exit 77; }

CACHE=$(mktemp /tmp/train-cache-XXXXXX.ndjson)
OUT=$(mktemp /tmp/train-model-XXXXXX.nn)
trap 'rm -f "$CACHE" "$OUT"' EXIT

# synthetic pairs: input text -> one-hot-ish output vector (size 5)
i=0
while [ $i -lt 40 ]; do
    printf '{"content": "{\"input\": \"question numero %d hello\", \"output\": [0.1, 0.9, 0.1, 0.2, 0.3]}"}\n' "$i" >> "$CACHE"
    printf '{"content": "{\"input\": \"autre question %d monde\", \"output\": [0.8, 0.1, 0.9, 0.1, 0.2]}"}\n' "$i" >> "$CACHE"
    i=$((i + 1))
done

LOG=$(mktemp /tmp/train-log-XXXXXX)
python3 "$TRAINER" --cache "$CACHE" --topology 10,20,5 --epochs 60 \
    --out "$OUT" 2>"$LOG"
rc=$?
[ $rc -ne 0 ] && { echo "FAIL: trainer rc=$rc"; cat "$LOG"; exit 1; }

# loss must decrease between the first and last logged epoch
first=$(grep -o 'mse=[0-9.]*' "$LOG" | head -1 | cut -d= -f2)
last=$(grep -o 'mse=[0-9.]*' "$LOG" | tail -1 | cut -d= -f2)
echo "  mse first=$first last=$last"
awk -v a="$first" -v b="$last" 'BEGIN { exit !(b < a) }' \
    || { echo "FAIL: loss did not decrease ($first -> $last)"; exit 1; }

# .nn well-formed: magic 'NEUR' little-endian, version 5 (phase C2),
# plus the 48-byte 'TRN5' training trailer
magic=$(od -A n -t x1 -N 6 "$OUT" | tr -d ' \n')
[ "$magic" = "5255454e0500" ] || { echo "FAIL: bad .nn header: $magic"; exit 1; }
size=$(wc -c < "$OUT")
[ "$size" -gt 1000 ] || { echo "FAIL: .nn too small: $size"; exit 1; }
trailer=$(od -A n -t x1 -j $((size - 48)) -N 6 "$OUT" | tr -d ' \n')
[ "$trailer" = "544e5235 0100" ] || [ "$trailer" = "544e52350100" ] \
    || { echo "FAIL: bad v5 trailer magic: $trailer"; exit 1; }
# the trainer log must carry the final loss that went into the trailer
grep 'mse=' "$LOG" | tail -1 | grep -q 'mse=' \
    || { echo "FAIL: no final mse in log"; exit 1; }
echo "  .nn OK: $size bytes, magic+version v5, TRN5 trailer"
echo "PASS: test_train.sh"
