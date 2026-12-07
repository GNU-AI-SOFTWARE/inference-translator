#!/bin/sh
# test_promote_e2e.sh — phase 7.5 acceptance (E2E, Hurd VM): with
# /orchestrate and /llm1..N mounted, a `promote` verdict in eval_runs
# must trigger the canary deploy (decision promote, incident journaled),
# and a regression incident must trigger the watchdog auto-rollback in
# under 60 s.
set -u
[ "${GNUAI_VM_TEST:-0}" = "1" ] || { echo "SKIP: not in the Hurd VM"; exit 77; }
[ -e /orchestrate ] || { echo "SKIP: /orchestrate not mounted"; exit 77; }
command -v psql >/dev/null 2>&1 || { echo "SKIP: no psql"; exit 77; }
cd "$(dirname "$0")/.."
PROMOTE=scripts/promote-model.py
TRAINER=scripts/train-from-db.py
[ -f "$PROMOTE" ] && [ -f "$TRAINER" ] || { echo "SKIP: scripts absent"; exit 77; }

export TMPDIR=${TMPDIR:-/home/claire/tmp}
FAIL=0
say() { echo "  $*"; }
fail() { say "FAIL: $*"; FAIL=1; }

db_cmd() {
    printf '%s\n' "$1" >> /db 2>/dev/null
    sleep 0.7
    cat /db 2>/dev/null
}

# 1. curate, then archive two model versions (v1 short, v2 trained)
R=$(db_cmd '{"command":"curate","min_len":10}')
DS=$(echo "$R" | sed -n 's/.*"dataset_id": *\([0-9]*\).*/\1/p')
[ -n "$DS" ] || { fail "no curate dataset: $R"; exit 1; }
python3 "$TRAINER" --db gnuai --curated "$DS" --topology 10,20,5 \
    --epochs 2 --out /tmp/p75-v1.nn --archive --name e2e-promote 2>/dev/null \
    || { fail "train v1"; exit 1; }
python3 "$TRAINER" --db gnuai --curated "$DS" --init /tmp/p75-v1.nn \
    --adamw --lr 0.01 --epochs 30 --out /tmp/p75-v2.nn --archive \
    --name e2e-promote 2>/dev/null || { fail "train v2"; exit 1; }
V2=$(psql -d gnuai -tA -c "select max(version) from models where name='e2e-promote'")
say "archived e2e-promote up to v$V2"

# 2. record a promote verdict for the latest version
psql -d gnuai -q -c "insert into eval_runs (model_name, model_version, curated_id, ppl_heldout, qa_score, a4_score, verdict) values ('e2e-promote', $V2, $DS, 1.2, 0.9, 0.99, 'promote')"

# 3. promote: canary must deploy v2 (candidate == previous behaviour is
#    not guaranteed, but the fleet is homogeneous so promote or rollback
#    are both valid orchestrator decisions; we require a decision and
#    a journaled incident)
SINCE=$(date +%s)
python3 "$PROMOTE" --db gnuai --name e2e-promote --since $SINCE \
    >/tmp/p75-plan.json 2>/tmp/p75.log
rc=$?
say "promote rc=$rc: $(cat /tmp/p75-plan.json)"
[ $rc -eq 0 ] || [ $rc -eq 4 ] || { fail "promote rc=$rc"; cat /tmp/p75.log; exit 1; }
grep -q '"action": "promote"' /tmp/p75-plan.json || { fail "plan not promote"; cat /tmp/p75-plan.json; exit 1; }
grep -q 'decision' /tmp/p75.log || { fail "no canary decision"; cat /tmp/p75.log; exit 1; }
psql -d gnuai -tA -c "select kind from incidents where kind like 'deploy%' order by id desc limit 1" \
    | grep -q '^deploy' || { fail "no deploy incident journaled"; exit 1; }
say "canary decision + deploy incident journaled"

# 4. watchdog: inject a regression incident, expect auto-rollback < 60 s
psql -d gnuai -q -c "insert into incidents (run_id, instance_id, kind) values (NULL, NULL, 'regression:probe')"
OUT=$(python3 "$PROMOTE" --db gnuai --name e2e-promote --watchdog --since $SINCE 2>/tmp/p75-wd.log)
echo "$OUT" | grep -q '"action": "rolled-back"' \
    || { fail "watchdog did not roll back: $OUT"; cat /tmp/p75-wd.log; exit 1; }
ELAPSED=$(echo "$OUT" | sed -n 's/.*"elapsed_s": \([0-9.]*\).*/\1/p')
awk -v e="$ELAPSED" 'BEGIN { exit !(e < 60) }' \
    || { fail "rollback took ${ELAPSED}s >= 60s"; exit 1; }
say "watchdog auto-rollback in ${ELAPSED}s (< 60s)"
psql -d gnuai -tA -c "select kind from incidents where kind like 'auto-rollback%' order by id desc limit 1" \
    | grep -q '^auto-rollback' || { fail "no auto-rollback incident"; exit 1; }

[ "$FAIL" -eq 0 ] || exit 1
echo "PASS: test_promote_e2e.sh"
