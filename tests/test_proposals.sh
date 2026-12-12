# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

#!/bin/sh
# test_proposals.sh — phase 8.5: the agent opens fix proposals from
# /db incidents; merging is refused without human approval, and even
# approved proposals are refused when tests go red.  Only approved +
# green merges.
set -u
cd "$(dirname "$0")"
. ./e2e-local.sh
cd "$E2E_ROOT"
SCRIPTS=$E2E_ROOT/../GNU-AI-SOFTWARE/scripts
PROPOSE=$SCRIPTS/agent-propose.py
REVIEW=$SCRIPTS/review-proposal.sh
MERGE=$SCRIPTS/merge-proposal.sh
[ -f "$PROPOSE" ] && [ -f "$REVIEW" ] && [ -f "$MERGE" ] || { echo "SKIP: scripts absent"; exit 77; }
command -v git >/dev/null 2>&1 || { echo "SKIP: no git"; exit 77; }

TREP="test-target-$$"
FAIL=0
say() { echo "  $*"; }
fail() { say "FAIL: $*"; FAIL=1; }

# target repo: green tests, one fixable file
TARGET=$(mktemp -d /tmp/prop-target-XXXXXX)
PROPDIR=$(mktemp -d /tmp/prop-dir-XXXXXX)
trap 'rm -rf "$TARGET" "$PROPDIR"' EXIT
echo "0.1.0" > "$TARGET/VERSION"
echo "hello" > "$TARGET/file.txt"
printf 'check:\n\t@echo "checks ok"\n' > "$TARGET/Makefile"
git -C "$TARGET" init -q
git -C "$TARGET" add -A
git -C "$TARGET" -c user.email=t@t -c user.name=t commit -qm init

# incidents: 3 crash + 1 timeout (timeout below threshold 2).
# --since scopes to this run so older incidents (real /db on the VM)
# do not pollute the counts.
SINCE_T=$(date +%s)
sleep 1
psql -d "$TEST_DB" -q -c "insert into incidents (run_id, instance_id, kind) values (NULL, NULL, 'crash:a'), (NULL, NULL, 'crash:b'), (NULL, NULL, 'crash:c'), (NULL, NULL, 'timeout:x')"

# 1. agent opens one proposal for crash (3 >= 2), none for timeout
OUT=$(python3 "$PROPOSE" --db "$TEST_DB" --repo "$TREP" \
      --min-incidents 2 --since "$SINCE_T" --proposals-dir "$PROPDIR" 2>/tmp/prop.log)
echo "$OUT" | grep -q '"opened": 1' || { fail "opened: $OUT"; cat /tmp/prop.log; exit 1; }
PID=$(psql -d "$TEST_DB" -tA -c "select id from fix_proposals where incident_kind='crash' and repo='$TREP'")
[ -n "$PID" ] || { fail "no proposal row"; exit 1; }
ST=$(psql -d "$TEST_DB" -tA -c "select status from fix_proposals where id=$PID")
[ "$ST" = "proposed" ] || { fail "status=$ST"; exit 1; }
PATCH=$(psql -d "$TEST_DB" -tA -c "select patch_path from fix_proposals where id=$PID")
[ -f "$PATCH" ] || { fail "patch stub missing"; exit 1; }
say "proposal $PID opened (crash x3), status=proposed"

# 2. re-run does not duplicate
python3 "$PROPOSE" --db "$TEST_DB" --repo "$TREP" --min-incidents 2 \
    --since "$SINCE_T" --proposals-dir "$PROPDIR" 2>/dev/null | grep -q '"opened": 0' \
    || { fail "duplicate proposal opened"; exit 1; }
say "no duplicate proposal"

# 3. merge without review -> refused
sh "$MERGE" --id "$PID" --repo-dir "$TARGET" --db "$TEST_DB" >/dev/null 2>/tmp/merge1.log
[ $? -eq 4 ] || { fail "unreviewed merge not refused"; cat /tmp/merge1.log; exit 1; }
grep -q 'human approval required' /tmp/merge1.log || { fail "no refusal log"; cat /tmp/merge1.log; exit 1; }
say "merge refused without human review (rc=4)"

# 4. reject path
sh "$REVIEW" --id "$PID" --reject --reviewer alice --db "$TEST_DB" >/dev/null 2>&1 \
    || { fail "reject failed"; exit 1; }
sh "$MERGE" --id "$PID" --repo-dir "$TARGET" --db "$TEST_DB" >/dev/null 2>&1
[ $? -eq 4 ] || { fail "rejected merge not refused"; exit 1; }
say "rejected proposal cannot merge (rc=4)"

# 5. new proposal, approved by human, but patch makes tests red -> refused
psql -d "$TEST_DB" -q -c "insert into incidents (run_id, instance_id, kind) values (NULL, NULL, 'timeout:y'), (NULL, NULL, 'timeout:z')"
python3 "$PROPOSE" --db "$TEST_DB" --repo "$TREP" --min-incidents 2 \
    --since "$SINCE_T" --proposals-dir "$PROPDIR" 2>/dev/null | grep -qE '"opened": [1-9]' || { fail "timeout proposal not opened"; exit 1; }
PID2=$(psql -d "$TEST_DB" -tA -c "select id from fix_proposals where incident_kind='timeout' and repo='$TREP'")
# make the patch real but breaking: replace the Makefile check with a failure
printf -- '--- a/Makefile\n+++ b/Makefile\n@@ -1,2 +1,2 @@\n-check:\n-\t@echo "checks ok"\n+check:\n+\t@exit 1\n' > "$PROPDIR/$PID2.patch"
psql -d "$TEST_DB" -q -c "update fix_proposals set patch_path='$PROPDIR/$PID2.patch' where id=$PID2"
sh "$REVIEW" --id "$PID2" --approve --reviewer bob --db "$TEST_DB" >/dev/null 2>&1 \
    || { fail "approve failed"; exit 1; }
sh "$MERGE" --id "$PID2" --repo-dir "$TARGET" --db "$TEST_DB" >/dev/null 2>/tmp/merge2.log
[ $? -eq 4 ] || { fail "red-tests merge not refused"; cat /tmp/merge2.log; exit 1; }
grep -q 'tests red' /tmp/merge2.log || { fail "no red log"; cat /tmp/merge2.log; exit 1; }
[ "$(cat "$TARGET/file.txt")" = "hello" ] || { fail "target modified despite refusal"; exit 1; }
say "approved but tests red -> merge refused (rc=4), repo untouched"

# 6. approved + green -> merged
printf -- '--- a/file.txt\n+++ b/file.txt\n@@ -1 +1 @@\n-hello\n+hello fixed\n' > "$PROPDIR/$PID2.patch"
sh "$MERGE" --id "$PID2" --repo-dir "$TARGET" --db "$TEST_DB" 2>/tmp/merge3.log
rc=$?
[ $rc -eq 0 ] || { fail "green merge rc=$rc"; cat /tmp/merge3.log; exit 1; }
[ "$(cat "$TARGET/file.txt")" = "hello fixed" ] || { fail "patch not applied"; exit 1; }
ST=$(psql -d "$TEST_DB" -tA -c "select status from fix_proposals where id=$PID2")
[ "$ST" = "merged" ] || { fail "status=$ST"; exit 1; }
say "approved + green -> merged (file.txt patched, status=merged)"

[ "$FAIL" -eq 0 ] || exit 1
echo "PASS: test_proposals.sh"
