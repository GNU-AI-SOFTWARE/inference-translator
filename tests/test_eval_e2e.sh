#!/bin/sh
# test_eval_e2e.sh — phase 7.4 acceptance (E2E, Hurd VM): train a
# candidate on the curated /db selection, archive it, then evaluate it
# in shadow mode against the current prod model; the result must land
# in eval_runs with a verdict, and a re-evaluation of the prod model
# must be recorded too.
set -u
[ "${GNUAI_VM_TEST:-0}" = "1" ] || { echo "SKIP: not in the Hurd VM"; exit 77; }
command -v psql >/dev/null 2>&1 || { echo "SKIP: no psql"; exit 77; }
cd "$(dirname "$0")/.."
TRAINER=scripts/train-from-db.py
EVAL=scripts/evaluate-model.py
[ -f "$TRAINER" ] && [ -f "$EVAL" ] || { echo "SKIP: scripts absent"; exit 77; }

export TMPDIR=${TMPDIR:-/home/claire/tmp}
FAIL=0
say() { echo "  $*"; }
fail() { say "FAIL: $*"; FAIL=1; }

db_cmd() {
    printf '%s\n' "$1" >> /db 2>/dev/null
    sleep 0.7
    cat /db 2>/dev/null
}

# 1. curate (if no curated dataset yet) and take the latest id
R=$(db_cmd '{"command":"curate","min_len":10}')
DS=$(echo "$R" | sed -n 's/.*"dataset_id": *\([0-9]*\).*/\1/p')
[ -n "$DS" ] || { fail "no curate dataset: $R"; exit 1; }
say "curated dataset id=$DS"

# 2. train a candidate on the selection and archive it
python3 "$TRAINER" --db gnuai --curated "$DS" --topology 10,20,5 \
    --epochs 30 --out /tmp/e2e-eval-cand.nn --archive --name e2e-eval \
    2>/tmp/e2e-eval-train.log || { fail "train rc=$?"; cat /tmp/e2e-eval-train.log; exit 1; }
CV=$(psql -d gnuai -tA -c "select max(version) from models where name='e2e-eval'")
say "candidate archived: models/e2e-eval v$CV"

# 3. shadow evaluation against prod (records into eval_runs)
python3 "$EVAL" --candidate /tmp/e2e-eval-cand.nn --db gnuai \
    --curated "$DS" --name e2e-eval --record 2>/tmp/e2e-eval.log
rc=$?
say "eval rc=$rc (0=promote, 3=hold)"
[ $rc -eq 0 ] || [ $rc -eq 3 ] || { fail "eval rc=$rc"; cat /tmp/e2e-eval.log; exit 1; }
grep -q 'ppl_heldout=' /tmp/e2e-eval.log || { fail "no metrics logged"; cat /tmp/e2e-eval.log; exit 1; }
grep -q 'recorded in eval_runs: ok' /tmp/e2e-eval.log || { fail "not recorded"; cat /tmp/e2e-eval.log; exit 1; }

# 4. the eval_runs row must exist with all three criteria + verdict
ROW=$(psql -d gnuai -tA -c "select ppl_heldout, qa_score, a4_score, verdict from eval_runs where model_name='e2e-eval' order by id desc limit 1")
echo "$ROW" | grep -qE '^[0-9.]+\|[0-9.]+\|[0-9.]+\|(promote|hold)$' \
    || { fail "bad eval_runs row: $ROW"; exit 1; }
say "eval_runs row: $ROW"

# 5. evaluating the prod model itself must yield a4 == 1.0 (self-agreement)
python3 "$TRAINER" --db gnuai --curated "$DS" --topology 10,20,5 \
    --epochs 2 --out /tmp/e2e-eval-prod.nn --archive --name e2e-eval 2>/dev/null
python3 "$EVAL" --candidate /tmp/e2e-eval-prod.nn --db gnuai \
    --curated "$DS" --name e2e-eval 2>/tmp/e2e-eval-prod.log
A4=$(sed -n 's/.*a4_score=\([0-9.]*\).*/\1/p' /tmp/e2e-eval-prod.log | head -1)
awk -v a="$A4" 'BEGIN { exit !(a >= 0.999) }' \
    || { fail "self-agreement a4=$A4 < 1"; exit 1; }
say "self-agreement a4=$A4 ok"

[ "$FAIL" -eq 0 ] || exit 1
echo "PASS: test_eval_e2e.sh"
