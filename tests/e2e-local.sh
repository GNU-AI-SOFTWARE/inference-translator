# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

#!/bin/sh
# e2e-local.sh — shared setup for the e2e tests (sourced, not executed).
#
# Two modes:
#   VM  (GNUAI_VM_TEST=1): /db and /orchestrate are Hurd translator
#   nodes; db_cmd writes/reads /db directly.
#   HOST (default): a disposable PostgreSQL cluster on port 5499 is
#   started, and db_cmd goes through db-translator-repl (the same
#   binary as the mounted /db translator, in stdin/stdout mode).
#
# Exports: DB_CMD (function db_cmd), TEST_DB (psql db name),
#          ORCHESTRATE (node path or stub file), VM_MODE=1|0.

# callers cd into the tests dir before sourcing this file
E2E_ROOT=$(cd "$PWD/.." && pwd)
# locate the db-translator stream binary: walk up from the tests dir
DBT_REPL=${DBT_REPL:-}
if [ -z "$DBT_REPL" ]; then
    d=$E2E_ROOT
    while [ "$d" != "/" ]; do
        for b in db-translator-repl db-translator; do
            [ -x "$d/data-base-translator/src/$b" ] && DBT_REPL="$d/data-base-translator/src/$b"
        done
        [ -n "$DBT_REPL" ] && break
        d=$(dirname "$d")
    done
fi
# on Linux the stream binary is db-translator (the -repl name is Hurd-only)

if [ "${GNUAI_VM_TEST:-0}" = "1" ] && [ -e /db ]; then
    VM_MODE=1
    TEST_DB=gnuai
    ORCHESTRATE=${ORCHESTRATE:-/orchestrate}
    db_cmd() {
        printf '%s\n' "$1" >> /db 2>/dev/null
        sleep 0.7
        cat /db 2>/dev/null
    }
    return 0 2>/dev/null || exit 0
fi

# ---- host mode: disposable PostgreSQL cluster -------------------------
VM_MODE=0
TEST_DB=gnuai
ORCHESTRATE=${ORCHESTRATE:-/tmp/e2e-orchestrate-stub}

if command -v initdb >/dev/null 2>&1; then
    PGBIN=$(dirname "$(command -v initdb)")
else
    PGBIN=$(ls -d /usr/lib/postgresql/*/bin 2>/dev/null | tail -1)
fi
for t in initdb pg_ctl psql; do
    command -v $t >/dev/null 2>&1 || PATH="$PGBIN:$PATH"
done
export PATH
command -v initdb >/dev/null 2>&1 || { echo "SKIP: no initdb"; exit 77; }
command -v psql >/dev/null 2>&1 || { echo "SKIP: no psql"; exit 77; }
[ -x "$DBT_REPL" ] || { echo "SKIP: $DBT_REPL not built"; exit 77; }

E2E_WORK=$(mktemp -d /tmp/e2e-pg-XXXXXX)
E2E_PORT=5499
fuser -k ${E2E_PORT}/tcp 2>/dev/null
sleep 1
if [ "$(id -u)" = "0" ]; then
    chown -R postgres "$E2E_WORK" 2>/dev/null
    ASPG="su postgres -c"
else
    ASPG="sh -c"
fi
$ASPG "initdb -D $E2E_WORK/cluster -U gnuai --auth=trust" >/dev/null 2>&1 \
    || { echo "SKIP: initdb failed"; exit 77; }
$ASPG "pg_ctl -D $E2E_WORK/cluster -o \"-p $E2E_PORT -k $E2E_WORK -c listen_addresses=127.0.0.1\" -l $E2E_WORK/pg.log start" >/dev/null 2>&1
sleep 1
export PGHOST=$E2E_WORK PGPORT=$E2E_PORT PGUSER=gnuai
createdb -d postgres -h "$E2E_WORK" -p $E2E_PORT -U gnuai gnuai 2>/dev/null || createdb gnuai
psql -d gnuai -q -c 'select 1' >/dev/null 2>&1 || { echo "SKIP: cluster not up"; exit 77; }
# apply the frozen /db schema (on the VM the db-translator does it at mount)
if [ -n "$DBT_REPL" ] && [ -x "$DBT_REPL" ]; then
    SCHEMA=$(dirname "$DBT_REPL")/../schema.sql
    [ -f "$SCHEMA" ] && psql -d gnuai -q -f "$SCHEMA" >/dev/null 2>&1
fi

# orchestrate stub: a plain append-only file; the canary transport
# cannot be exercised on the host (no Hurd translators), the tests
# only check that a response was read and the side effects happened.
: > "$ORCHESTRATE"

# db_cmd via the repl binary (same code path as the mounted /db)
CONNINFO="host=127.0.0.1 port=$E2E_PORT dbname=gnuai user=gnuai"
db_cmd() {
    printf '%s\n' "$1" | "$DBT_REPL" --conninfo "$CONNINFO" 2>/dev/null
}

# seed_training_data — 120 trainer-shaped rows via db_cmd (host mode
# starts from an empty cluster; on the VM the real corpus is used)
seed_training_data() {
    python3 - "$1" <<'PYEOF' > "$E2E_WORK/seed.jsonl"
import json, hashlib, sys
n = int(sys.argv[1]) if len(sys.argv) > 1 else 120
for i in range(n):
    q = [round(0.1 + (i % 97) * 0.01, 4), round(0.2 + (i % 13) * 0.03, 4)]
    a = [round(0.1 + (i % 5) * 0.15, 2), round(0.9 - (i % 4) * 0.1, 2),
         0.1, 0.2, 0.3]
    content = json.dumps({'input': q, 'output': a})
    cs = hashlib.sha256(content.encode()).hexdigest()
    print(json.dumps({'table': 'training_data',
                      'row': {'source_url': 'seed://%d' % i,
                              'content': content, 'checksum': cs}}))
PYEOF
    while IFS= read -r line; do
        db_cmd "$line" >/dev/null
    done < "$E2E_WORK/seed.jsonl"
}

# teardown on exit
e2e_local_cleanup() {
    $ASPG "pg_ctl -D $E2E_WORK/cluster stop -m immediate" >/dev/null 2>&1
    rm -rf "$E2E_WORK"
}
trap e2e_local_cleanup EXIT
