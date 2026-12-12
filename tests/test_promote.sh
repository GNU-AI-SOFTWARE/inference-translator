# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

#!/bin/sh
# test_promote.sh — phase 7.5 decision logic on a disposable PostgreSQL
# cluster: latest eval_runs verdict + model versions -> promote/hold
# plan.  The canary transport itself is covered by test_promote_e2e.sh
# on the Hurd VM.
set -u
cd "$(dirname "$0")/.."
PROMOTE=scripts/promote-model.py
[ -f "$PROMOTE" ] || { echo "SKIP: $PROMOTE absent"; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "SKIP: no python3"; exit 77; }

# --- disposable PostgreSQL cluster (same pattern as test_pg.sh) -------
command -v initdb >/dev/null 2>&1 || PGBIN=$(ls -d /usr/lib/postgresql/*/bin 2>/dev/null | tail -1)
[ -n "${PGBIN:-}" ] || PGBIN=$(dirname "$(command -v initdb)")
for t in initdb pg_ctl psql; do
    command -v $t >/dev/null 2>&1 || export PATH="$PGBIN:$PATH"
done
command -v initdb >/dev/null 2>&1 || { echo "SKIP: no initdb"; exit 77; }

WORK=$(mktemp -d /tmp/promote-pg-XXXXXX)
PORT=5499
fuser -k ${PORT}/tcp 2>/dev/null
sleep 1
if [ "$(id -u)" = "0" ]; then
    chown -R postgres "$WORK" 2>/dev/null
    ASPG="su postgres -c"
else
    ASPG="sh -c"
fi
$ASPG "initdb -D $WORK/cluster -U gnuai --auth=trust" >/dev/null 2>&1 \
    || { echo "SKIP: initdb failed"; exit 77; }
$ASPG "pg_ctl -D $WORK/cluster -o \"-p $PORT -k $WORK\" -l $WORK/pg.log start" >/dev/null 2>&1
sleep 1
trap '$ASPG "pg_ctl -D $WORK/cluster stop -m immediate" >/dev/null 2>&1; rm -rf "$WORK"' EXIT
export PGPORT=$PORT PGHOST=$WORK PGUSER=gnuai
createdb -U gnuai -h "$WORK" -p $PORT promo 2>/dev/null || createdb promo

psql -d promo -q <<'SQL'
create table models (id bigserial primary key, name text, version int,
                     payload text, created_at timestamptz default now(),
                     unique(name, version));
create table eval_runs (id bigserial primary key,
                        created_at timestamptz default now(),
                        model_name text, model_version int,
                        curated_id bigint, ppl_heldout double precision,
                        qa_score double precision, a4_score double precision,
                        baseline_name text, baseline_version int,
                        verdict text);
insert into models (name, version, payload) values
  ('m', 1, '00'), ('m', 2, '00'), ('m', 3, '00');
insert into eval_runs (model_name, model_version, ppl_heldout, qa_score,
                       a4_score, verdict) values
  ('m', 2, 1.5, 0.9, 0.99, 'promote'),   -- stale: not the latest version
  ('m', 3, 1.4, 0.95, 0.99, 'promote');  -- latest -> promote
insert into eval_runs (model_name, model_version, ppl_heldout, qa_score,
                       a4_score, verdict) values
  ('other', 1, 2.0, 0.1, 0.5, 'hold');
SQL

# latest eval for m is v3 promote, candidate v3, previous v2
OUT=$(python3 "$PROMOTE" --db promo --name m --dry-run 2>/dev/null)
echo "$OUT" | grep -q '"action": "promote"' \
    || { echo "FAIL: expected promote, got: $OUT"; exit 1; }
echo "$OUT" | grep -q '"candidate": 3' || { echo "FAIL: candidate: $OUT"; exit 1; }
echo "$OUT" | grep -q '"previous": 2' || { echo "FAIL: previous: $OUT"; exit 1; }
echo "  promote plan ok: $OUT"

# hold when the latest verdict is hold
psql -d promo -q -c "insert into eval_runs (model_name, model_version, ppl_heldout, qa_score, a4_score, verdict) values ('m', 3, 9.9, 0.0, 0.1, 'hold')"
python3 "$PROMOTE" --db promo --name m --dry-run >/tmp/promote-hold.json 2>/dev/null
rc=$?
[ $rc -eq 3 ] || { echo "FAIL: hold rc=$rc"; cat /tmp/promote-hold.json; exit 1; }
grep -q '"action": "hold"' /tmp/promote-hold.json || { echo "FAIL: hold plan"; cat /tmp/promote-hold.json; exit 1; }
echo "  hold plan ok (rc=3)"

# no eval at all -> hold rc 3
python3 "$PROMOTE" --db promo --name nosuch --dry-run >/dev/null 2>&1
[ $? -eq 3 ] || { echo "FAIL: no-eval rc"; exit 1; }
echo "  no-eval hold ok"
echo "PASS: test_promote.sh"
