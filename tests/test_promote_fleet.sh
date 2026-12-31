# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

#!/bin/sh
# test_promote_fleet.sh — phase 8.3: progressive fleet promotion.  A
# canary-ok release is rolled out node by node, each step traced in
# /db; the fleet reaches 100 % in < 1 h.  A node whose checks fail
# stops the rollout and the remaining nodes are not touched.
set -u
cd "$(dirname "$0")"
. ./e2e-local.sh
export INGEST_ALLOW_UNSIGNED=1   # unsigned local test fixtures: explicit flag, no env bypass
cd "$E2E_ROOT"
PROMOTE=$E2E_ROOT/../GNU-AI-SOFTWARE/scripts/promote-fleet.sh
PUBLISH=$E2E_ROOT/../GNU-AI-SOFTWARE/scripts/publish-release.sh
[ -f "$PROMOTE" ] && [ -f "$PUBLISH" ] || { echo "SKIP: scripts absent"; exit 77; }
command -v git >/dev/null 2>&1 || { echo "SKIP: no git"; exit 77; }

FAIL=0
say() { echo "  $*"; }
fail() { say "FAIL: $*"; FAIL=1; }

mk_node() {  # mk_node <dir> <version> <green|crash>
    mkdir -p "$1/tests"
    echo "$2" > "$1/VERSION"
    if [ "$3" = "crash" ]; then
        printf 'check:\n\t@echo "Segmentation fault (core dumped)"\n' > "$1/Makefile"
    else
        printf 'check:\n\t@echo "checks ok"\n' > "$1/Makefile"
        printf '#!/bin/sh\necho ok\n' > "$1/tests/fuzz.sh"
        printf '#!/bin/sh\necho ok\n' > "$1/tests/test_security.sh"
        chmod +x "$1/tests/fuzz.sh" "$1/tests/test_security.sh"
    fi
}

REPO=$(mktemp -d /tmp/fleet-repo-XXXXXX)
PUB=$(mktemp -d /tmp/fleet-pub-XXXXXX)
N1=$(mktemp -d /tmp/fleet-n1-XXXXXX); N2=$(mktemp -d /tmp/fleet-n2-XXXXXX); N3=$(mktemp -d /tmp/fleet-n3-XXXXXX)
trap 'rm -rf "$REPO" "$PUB" "$N1" "$N2" "$N3"' EXIT
mk_node "$N1" 0.1.0 green; mk_node "$N2" 0.1.0 green; mk_node "$N3" 0.1.0 green
mk_node "$REPO" 0.2.0 green
git -C "$REPO" init -q
git -C "$REPO" add -A
git -C "$REPO" -c user.email=t@t -c user.name=t commit -qm v2
git -C "$REPO" tag v0.2.0
sh "$PUBLISH" "$REPO" "$PUB" >/dev/null 2>&1 || { fail "publish"; exit 1; }
RN=$(basename "$REPO")

# --- full rollout on 3 green nodes ---------------------------------------
OUT=$(sh "$PROMOTE" --repo "$RN" --version 0.2.0 --dir "$PUB" \
      --nodes "$N1 $N2 $N3" --db "$TEST_DB" --max-seconds 3600 2>/tmp/fleet.log)
rc=$?
[ $rc -eq 0 ] || { fail "rollout rc=$rc"; cat /tmp/fleet.log; exit 1; }
echo "$OUT" | grep -q '"verdict": "fleet-promoted"' || { fail "verdict: $OUT"; exit 1; }
echo "$OUT" | grep -q '"nodes": 3' || { fail "nodes: $OUT"; exit 1; }
for n in "$N1" "$N2" "$N3"; do
    [ "$(cat "$n/VERSION")" = "0.2.0" ] || { fail "$n not at 0.2.0"; exit 1; }
    [ "$(cat "$n/.previous-version" 2>/dev/null)" = "0.1.0" ] || { fail "$n previous not saved"; exit 1; }
done
N=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://$RN/v0.2.0' and status like 'fleet:%:ok'")
[ "$N" = "3" ] || { fail "fleet step rows=$N (want 3)"; exit 1; }
N=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://$RN/v0.2.0' and status like 'fleet-promoted:%'")
[ "$N" = "1" ] || { fail "fleet-promoted row=$N"; exit 1; }
say "3/3 nodes at v0.2.0, 3 step rows + fleet-promoted: $OUT"

# --- rollout stops on a failing node --------------------------------------
mk_node "$REPO" 0.3.0 crash
git -C "$REPO" add -A
git -C "$REPO" -c user.email=t@t -c user.name=t commit -qm v3
git -C "$REPO" tag v0.3.0
sh "$PUBLISH" "$REPO" "$PUB" >/dev/null 2>&1
N4=$(mktemp -d /tmp/fleet-n4-XXXXXX); N5=$(mktemp -d /tmp/fleet-n5-XXXXXX)
mk_node "$N4" 0.2.0 crash   # this node's canary will crash
mk_node "$N5" 0.2.0 green   # must NOT be touched
sh "$PROMOTE" --repo "$RN" --version 0.3.0 --dir "$PUB" \
    --nodes "$N4 $N5" --db "$TEST_DB" >/dev/null 2>/tmp/fleet2.log
rc=$?
[ $rc -eq 4 ] || { fail "failing rollout rc=$rc (want 4)"; cat /tmp/fleet2.log; exit 1; }
[ "$(cat "$N5/VERSION")" = "0.2.0" ] || { fail "N5 was touched despite failure"; exit 1; }
N=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://$RN/v0.3.0' and status like 'fleet:%'")
[ "$N" = "1" ] || { fail "only the failed node should be traced (N=$N)"; exit 1; }
say "failing node stops the rollout (rc=4), later nodes untouched"
rm -rf "$N4" "$N5"

[ "$FAIL" -eq 0 ] || exit 1
echo "PASS: test_promote_fleet.sh"
