# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

#!/bin/sh
# test_release.sh — phase 8.1: publish a release artifact (git tag ->
# tar.gz + .sha256 [+ .sig]) and ingest it with verification.  A
# tampered artifact must be rejected (exit 4) and recorded as error.
set -u
cd "$(dirname "$0")"
. ./e2e-local.sh          # host local PG (VM mode also works)
cd "$E2E_ROOT"
PUBLISH=$E2E_ROOT/../GNU-AI-SOFTWARE/scripts/publish-release.sh
INGEST=scripts/ingest-release.py
[ -f "$PUBLISH" ] && [ -f "$INGEST" ] || { echo "SKIP: scripts absent"; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "SKIP: no python3"; exit 77; }
command -v git >/dev/null 2>&1 || { echo "SKIP: no git"; exit 77; }

FAIL=0
say() { echo "  $*"; }
fail() { say "FAIL: $*"; FAIL=1; }

# --- a throwaway git repo with a tag -----------------------------------
REPO=$(mktemp -d /tmp/rel-repo-XXXXXX)
PUB=$(mktemp -d /tmp/rel-pub-XXXXXX)
trap 'rm -rf "$REPO" "$PUB"' EXIT
git -C "$REPO" init -q
echo "0.1.0" > "$REPO/VERSION"
echo "hello release" > "$REPO/README.md"
git -C "$REPO" add -A
git -C "$REPO" -c user.email=t@t -c user.name=t commit -qm init
git -C "$REPO" tag v0.1.0

# --- publish ------------------------------------------------------------
sh "$PUBLISH" "$REPO" "$PUB" >/dev/null 2>&1 || { fail "publish rc=$?"; exit 1; }
ART=$(ls "$PUB"/*.tar.gz 2>/dev/null | head -1)
[ -n "$ART" ] || { fail "no artifact published"; exit 1; }
[ -f "$ART.sha256" ] || { fail "no .sha256 sidecar"; exit 1; }
[ -f "$PUB/index.json" ] || { fail "no index.json"; exit 1; }
grep -q '"name": "rel-repo-' "$PUB/index.json" || { fail "index entry missing"; exit 1; }
say "published $ART + .sha256 + index.json"

# --- unsigned release without --allow-unsigned must be rejected --------
python3 "$INGEST" --dir "$PUB" --repo "$(basename "$REPO")" --db "$TEST_DB" >/dev/null 2>/tmp/rel-uns.log
rc=$?
[ $rc -eq 4 ] || { fail "unsigned ingest rc=$rc (want 4)"; cat /tmp/rel-uns.log; exit 1; }
say "unsigned release rejected without --allow-unsigned (rc=4)"

# --- ingest: good artifact (explicit opt-in for the unsigned fixture) --
OUT=$(python3 "$INGEST" --dir "$PUB" --repo "$(basename "$REPO")" --db "$TEST_DB" --allow-unsigned 2>/tmp/rel-ing.log)
rc=$?
[ $rc -eq 0 ] || { fail "ingest rc=$rc"; cat /tmp/rel-ing.log; exit 1; }
echo "$OUT" | grep -q '"status": "ok"' || { fail "no ok status: $OUT"; exit 1; }
N=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://%v0.1.0' and status like 'ok%'")
[ "$N" = "1" ] || { fail "ingest_jobs row missing (N=$N)"; exit 1; }
say "verified + ingested: $OUT"

# --- duplicate ingestion is a no-op --------------------------------------
python3 "$INGEST" --dir "$PUB" --repo "$(basename "$REPO")" --db "$TEST_DB" --allow-unsigned >/dev/null 2>&1
N=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://%v0.1.0' and status like 'ok%'")
[ "$N" = "1" ] || { fail "duplicate ingested twice (N=$N)"; exit 1; }
say "duplicate ingest -> no second row"

# --- tampered artifact must be rejected ----------------------------------
N0=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://%v0.1.0' and status like 'error%'")
printf 'tampered' >> "$ART"
python3 "$INGEST" --dir "$PUB" --repo "$(basename "$REPO")" --db "$TEST_DB" --allow-unsigned >/dev/null 2>/tmp/rel-bad.log
rc=$?
[ $rc -eq 4 ] || { fail "tampered ingest rc=$rc (want 4)"; cat /tmp/rel-bad.log; exit 1; }
grep -q 'REJECTED' /tmp/rel-bad.log || { fail "no REJECTED log"; cat /tmp/rel-bad.log; exit 1; }
N=$(psql -d "$TEST_DB" -tA -c "select count(*) from ingest_jobs where source_url like 'release://%v0.1.0' and status like 'error%'")
[ "$N" = "$((N0 + 1))" ] || { fail "error not recorded (N=$N, was $N0)"; exit 1; }
say "tampered artifact rejected (rc=4) + error recorded"

# --- signature path (if openssl + key available) -------------------------
if command -v openssl >/dev/null 2>&1; then
    KEY=$(mktemp /tmp/rel-key-XXXXXX)
    openssl genpkey -algorithm rsa -pkeyopt rsa_keygen_bits:2048 -out "$KEY" 2>/dev/null \
        && openssl pkey -in "$KEY" -pubout -out "$KEY.pub" 2>/dev/null \
        || KEY=""
    if [ -n "$KEY" ]; then
        # republish with signing
        echo "0.2.0" > "$REPO/VERSION"
        git -C "$REPO" add -A
        git -C "$REPO" -c user.email=t@t -c user.name=t commit -qm v2
        git -C "$REPO" tag v0.2.0
        RELEASE_KEY="$KEY" sh "$PUBLISH" "$REPO" "$PUB" >/dev/null 2>&1
        ART2=$(ls "$PUB"/*v0.2.0.tar.gz | head -1)
        [ -f "$ART2.sig" ] || { fail "no .sig produced"; exit 1; }
        RELEASE_PUBKEY="$KEY.pub" python3 "$INGEST" --dir "$PUB" \
            --repo "$(basename "$REPO")" --version 0.2.0 --db "$TEST_DB" \
            >/dev/null 2>&1 || { fail "signed ingest failed"; exit 1; }
        # corrupt the signature -> must be rejected
        printf 'x' | dd of="$ART2.sig" bs=1 seek=10 conv=notrunc 2>/dev/null
        RELEASE_PUBKEY="$KEY.pub" python3 "$INGEST" --dir "$PUB" \
            --repo "$(basename "$REPO")" --version 0.2.0 --db "$TEST_DB" \
            >/dev/null 2>&1
        [ $? -eq 4 ] || { fail "bad sig not rejected"; exit 1; }
        # .sig present but no RELEASE_PUBKEY -> fail-closed, rc=4
        env -u RELEASE_PUBKEY python3 "$INGEST" --dir "$PUB" \
            --repo "$(basename "$REPO")" --version 0.2.0 --db "$TEST_DB" \
            >/dev/null 2>&1
        [ $? -eq 4 ] || { fail "sig without pubkey not rejected (fail-open)"; exit 1; }
        say "signature verified (ok), bad signature rejected (rc=4),"
        say "sig-without-pubkey rejected fail-closed (rc=4)"
        rm -f "$KEY" "$KEY.pub"
    fi
fi

[ "$FAIL" -eq 0 ] || exit 1
echo "PASS: test_release.sh"
