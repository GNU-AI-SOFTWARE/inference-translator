# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

#!/bin/sh
# test_rollback_fleet.sh — phase 8.4: after a fleet promotion, an
# incident in /db must trigger a full fleet rollback to the previous
# version in under 60 s, each step traced.  With no incident, the
# fleet stays stable.
set -u
cd "$(dirname "$0")"
. ./e2e-local.sh
export INGEST_ALLOW_UNSIGNED=1   # unsigned local test fixtures: explicit flag, no env bypass
cd "$E2E_ROOT"
PROMOTE=$E2E_ROOT/../GNU-AI-SOFTWARE/scripts/promote-fleet.sh
ROLLBACK=$E2E_ROOT/../GNU-AI-SOFTWARE/scripts/rollback-fleet.sh
PUBLISH=$E2E_ROOT/../GNU-AI-SOFTWARE/scripts/publish-release.sh
[ -f "$PROMOTE" ] && [ -f "$ROLLBACK" ] && [ -f "$PUBLISH" ] || { echo "SKIP: scripts absent"; exit 77; }
command -v git >/dev/null 2>&1 || { echo "SKIP: no git"; exit 77; }

FAIL=0
say() { echo "  $*"; }
fail() { say "FAIL: $*"; FAIL=1; }

mk_node() {
    mkdir -p "$1/tests"
    echo "$2" > "$1/VERSION"
    printf 'check:\n\t@echo "checks ok"\n' > "$1/Makefile"
    printf '#!/bin/sh\necho ok\n' > "$1/tests/fuzz.sh"
    printf '#!/bin/sh\necho ok\n' > "$1/tests/test_security.sh"
    chmod +x "$1/tests/fuzz.sh" "$1/tests/test_security.sh"
}

REPO=$(mktemp -d /tmp/rb-repo-XXXXXX)
PUB=$(mktemp -d /tmp/rb-pub-XXXXXX)
N1=$(mktemp -d /tmp/rb-n1-XXXXXX); N2=$(mktemp -d /tmp/rb-n2-XXXXXX)
trap 'rm -rf "$REPO" "$PUB" "$N1" "$N2"' EXIT
mk_node "$N1" 0.1.0; mk_node "$N2" 0.1.0
mk_node "$REPO" 0.2.0
git -C "$REPO" init -q
git -C "$REPO" add -A
git -C "$REPO" -c user.email=t@t -c user.name=t commit -qm v2
git -C "$REPO" tag v0.2.0
sh "$PUBLISH" "$REPO" "$PUB" >/dev/null 2>&1 || { fail "publish"; exit 1; }
RN=$(basename "$REPO")

# promote v0.2.0 on both nodes
sh "$PROMOTE" --repo "$RN" --version 0.2.0 --dir "$PUB" \
    --nodes "$N1 $N2" --db "$TEST_DB" >/dev/null 2>&1 \
    || { fail "promote"; exit 1; }
[ "$(cat "$N1/VERSION")" = "0.2.0" ] && [ "$(cat "$N2/VERSION")" = "0.2.0" ] \
    || { fail "promotion incomplete"; exit 1; }
say "fleet at v0.2.0 on both nodes"

# 1. no incident since the promotion -> stable, nodes untouched
SINCE=$(date +%s)
sleep 1
OUT=$(sh "$ROLLBACK" --repo "$RN" --version 0.2.0 --nodes "$N1 $N2" \
      --since "$SINCE" --db "$TEST_DB" --once 2>/dev/null)
echo "$OUT" | grep -q '"verdict": "stable"' || { fail "expected stable: $OUT"; exit 1; }
[ "$(cat "$N1/VERSION")" = "0.2.0" ] || { fail "stable run modified nodes"; exit 1; }
say "no incident -> stable, nodes untouched"

# 2. inject a crash incident -> full rollback < 60 s
psql -d "$TEST_DB" -q -c "insert into incidents (run_id, instance_id, kind) values (NULL, NULL, 'crash:node2')"
OUT=$(sh "$ROLLBACK" --repo "$RN" --version 0.2.0 --nodes "$N1 $N2" \
      --since "$SINCE" --db "$TEST_DB" --once --max-seconds 60 2>/tmp/rb.log)
rc=$?
[ $rc -eq 0 ] || { fail "rollback rc=$rc"; cat /tmp/rb.log; exit 1; }
echo "$OUT" | grep -q '"verdict": "rolled-back"' || { fail "verdict: $OUT"; exit 1; }
EL=$(echo "$OUT" | sed -n 's/.*"elapsed_s": \([0-9]*\).*/\1/p')
awk -v e="$EL" 'BEGIN { exit !(e < 60) }' || { fail "rollback ${EL}s >= 60s"; exit 1; }
for n in "$N1" "$N2"; do
    [ "$(cat "$n/VERSION")" = "0.1.0" ] || { fail "$n not restored to 0.1.0"; exit 1; }
done
N=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://$RN/v0.2.0' and status like 'rollback:%:ok'")
[ "$N" = "2" ] || { fail "rollback step rows=$N (want 2)"; exit 1; }
N=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://$RN/v0.2.0' and status like 'fleet-rolled-back:%'")
[ "$N" = "1" ] || { fail "fleet-rolled-back row=$N"; exit 1; }
say "rollback in ${EL}s (< 60 s): both nodes back at 0.1.0, 2 step rows + fleet-rolled-back"

[ "$FAIL" -eq 0 ] || exit 1
echo "PASS: test_rollback_fleet.sh"
