#!/bin/sh
# test_train_e2e.sh — phase 7.3 acceptance (E2E, Hurd VM): curate the
# real /db, train only on curated_datasets.selection (--curated),
# archive into the models table (version max+1), then resume from the
# emitted .nn (--init) and check the loss decreases and the version
# bumps again.
set -u
[ "${GNUAI_VM_TEST:-0}" = "1" ] || { echo "SKIP: not in the Hurd VM"; exit 77; }
[ -d /db ] && [ -w /db ] || { echo "SKIP: /db not mounted"; exit 77; }
command -v psql >/dev/null 2>&1 || { echo "SKIP: no psql"; exit 77; }
cd "$(dirname "$0")/.."
TRAINER=scripts/train-from-db.py
[ -f "$TRAINER" ] || { echo "SKIP: $TRAINER absent"; exit 77; }

export TMPDIR=${TMPDIR:-/home/claire/tmp}
FAIL=0
say() { echo "  $*"; }
fail() { say "FAIL: $*"; FAIL=1; }

db_cmd() {  # db_cmd '<json>' — append + read the response
    printf '%s\n' "$1" >> /db 2>/dev/null
    sleep 0.7
    cat /db 2>/dev/null
}

# 1. curate the real /db training_data (phase 7.2 command)
R=$(db_cmd '{"command":"curate","min_len":10}')
echo "$R" | grep -q '"command": *"curate"' || { fail "no curate response: $R"; exit 1; }
DS=$(echo "$R" | sed -n 's/.*"dataset_id": *\([0-9]*\).*/\1/p')
KEPT=$(echo "$R" | sed -n 's/.*"kept": *\([0-9]*\).*/\1/p')
say "curate ok: dataset_id=$DS kept=$KEPT"

# selection column must mirror the kept rows
SEL=$(psql -d gnuai -tA -c "select jsonb_array_length(selection) from curated_datasets where id=$DS")
[ "$SEL" = "$KEPT" ] || { fail "selection length $SEL != kept $KEPT"; exit 1; }
say "selection column ok: $SEL ids"

# 2. short run on the curated selection only, archived into models
python3 "$TRAINER" --db gnuai --curated "$DS" --topology 10,20,5 \
    --epochs 2 --out /tmp/e2e-train.nn --archive --name e2e-train \
    2>/tmp/e2e-train.log || { fail "train rc=$?"; cat /tmp/e2e-train.log; exit 1; }
grep -q "curated_datasets\[$DS\] selection" /tmp/e2e-train.log \
    || { fail "trainer did not use the curated selection"; cat /tmp/e2e-train.log; exit 1; }
grep -q 'archived' /tmp/e2e-train.log || { fail "no archive"; cat /tmp/e2e-train.log; exit 1; }
V1=$(psql -d gnuai -tA -c "select max(version) from models where name='e2e-train'")
say "short run+archive: models/e2e-train version=$V1"

# 3. incremental resume from the emitted model
python3 "$TRAINER" --db gnuai --curated "$DS" --init /tmp/e2e-train.nn \
    --adamw --lr 0.01 --epochs 40 --out /tmp/e2e-train2.nn --archive \
    --name e2e-train 2>/tmp/e2e-train2.log \
    || { fail "resume rc=$?"; cat /tmp/e2e-train2.log; exit 1; }
L2F=$(grep -o 'mse=[0-9.]*' /tmp/e2e-train2.log | head -1 | cut -d= -f2)
L2=$(grep -o 'mse=[0-9.]*' /tmp/e2e-train2.log | tail -1 | cut -d= -f2)
say "resume: $L2F -> $L2"
awk -v a="$L2F" -v b="$L2" 'BEGIN { exit !(b < a) }' \
    || fail "resumed run did not decrease ($L2F -> $L2)"
grep -q 'resumed weights' /tmp/e2e-train2.log || fail "no resume log"
V2=$(psql -d gnuai -tA -c "select max(version) from models where name='e2e-train'")
[ "$V2" -gt "$V1" ] || fail "version not bumped ($V1 -> $V2)"
say "models version bumped: $V1 -> $V2"

[ "$FAIL" -eq 0 ] || exit 1
echo "PASS: test_train_e2e.sh"
