# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

#!/bin/sh
# test_deploy_canary.sh — phase 8.2: deploy a verified release on one
# node, run the node checks (make check + fuzz + security) in the
# canary tree, compare the bench against the baseline, and record the
# verdict in /db.  A crashing check or a >20% bench regression must be
# rejected (exit 4).
set -u
cd "$(dirname "$0")"
. ./e2e-local.sh
export RELEASE_ALLOW_UNSIGNED=1   # unsigned local test fixtures          # host local PG (VM mode also works)
cd "$E2E_ROOT"
DEPLOY=$E2E_ROOT/../GNU-AI-SOFTWARE/scripts/deploy-canary.sh
PUBLISH=$E2E_ROOT/../GNU-AI-SOFTWARE/scripts/publish-release.sh
[ -f "$DEPLOY" ] && [ -f "$PUBLISH" ] || { echo "SKIP: scripts absent"; exit 77; }
command -v git >/dev/null 2>&1 || { echo "SKIP: no git"; exit 77; }

FAIL=0
say() { echo "  $*"; }
fail() { say "FAIL: $*"; FAIL=1; }

# --- fake node repo: tiny Makefile + green tests + a bench --------------
mk_node() {  # mk_node <dir> <version> <green|crash>
    mkdir -p "$1/tests"
    echo "$2" > "$1/VERSION"
    printf 'check:\n\t@echo "checks ok"\n' > "$1/Makefile"
    printf '#!/bin/sh\necho "fuzz ok"\n' > "$1/tests/fuzz.sh"
    printf '#!/bin/sh\necho "security ok"\n' > "$1/tests/test_security.sh"
    if [ "$3" = "crash" ]; then
        printf 'check:\n\t@echo "Segmentation fault (core dumped)"\n' > "$1/Makefile"
    fi
    chmod +x "$1/tests/fuzz.sh" "$1/tests/test_security.sh"
}

REPO=$(mktemp -d /tmp/can-repo-XXXXXX)
NODE=$(mktemp -d /tmp/can-node-XXXXXX)
PUB=$(mktemp -d /tmp/can-pub-XXXXXX)
trap 'rm -rf "$REPO" "$NODE" "$PUB"' EXIT

# baseline node: current deployment (v0.1.0, green)
mk_node "$NODE" 0.1.0 green
# release repo: v0.2.0 green
mk_node "$REPO" 0.2.0 green
git -C "$REPO" init -q
git -C "$REPO" add -A
git -C "$REPO" -c user.email=t@t -c user.name=t commit -qm v2
git -C "$REPO" tag v0.2.0
sh "$PUBLISH" "$REPO" "$PUB" >/dev/null 2>&1 || { fail "publish"; exit 1; }

# --- canary deploy of the green release ---------------------------------
OUT=$(sh "$DEPLOY" --repo "$(basename "$REPO")" --version 0.2.0 \
      --dir "$PUB" --node "$NODE" --db "$TEST_DB" 2>/tmp/can-deploy.log)
rc=$?
[ $rc -eq 0 ] || { fail "green canary rc=$rc"; cat /tmp/can-deploy.log; exit 1; }
echo "$OUT" | grep -q '"verdict": "canary-ok"' || { fail "verdict: $OUT"; exit 1; }
grep -q 'checks green' /tmp/can-deploy.log || { fail "checks not run"; cat /tmp/can-deploy.log; exit 1; }
N=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://%v0.2.0' and status like 'canary-ok%'")
[ "$N" = "1" ] || { fail "canary-ok not recorded (N=$N)"; exit 1; }
say "green canary accepted + recorded: $OUT"

# --- crashing release must be rejected ----------------------------------
mk_node "$REPO" 0.3.0 crash
git -C "$REPO" add -A
git -C "$REPO" -c user.email=t@t -c user.name=t commit -qm v3
git -C "$REPO" tag v0.3.0
sh "$PUBLISH" "$REPO" "$PUB" >/dev/null 2>&1
sh "$DEPLOY" --repo "$(basename "$REPO")" --version 0.3.0 \
    --dir "$PUB" --node "$NODE" --db "$TEST_DB" >/dev/null 2>/tmp/can-bad.log
rc=$?
[ $rc -eq 4 ] || { fail "crashing canary rc=$rc (want 4)"; cat /tmp/can-bad.log; exit 1; }
grep -q 'REJECTED' /tmp/can-bad.log || { fail "no REJECTED"; cat /tmp/can-bad.log; exit 1; }
N=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://%v0.3.0' and status like 'canary-failed%'")
[ "$N" = "1" ] || { fail "canary-failed not recorded (N=$N)"; exit 1; }
say "crashing release rejected (rc=4) + recorded"

# --- unverified release must be rejected --------------------------------
printf 'tampered' >> "$PUB/$(basename "$REPO")-v0.2.0.tar.gz"
sh "$DEPLOY" --repo "$(basename "$REPO")" --version 0.2.0 \
    --dir "$PUB" --node "$NODE" --db "$TEST_DB" >/dev/null 2>&1
rc=$?
# 0.2.0 was already ingested as ok -> duplicate path returns 0 but the
# artifact is now corrupt: ingest must reject it (rc 4 from ingest)
[ $rc -eq 4 ] || { fail "tampered canary rc=$rc (want 4)"; exit 1; }
say "tampered release rejected before deploy (rc=4)"

[ "$FAIL" -eq 0 ] || exit 1
echo "PASS: test_deploy_canary.sh"
