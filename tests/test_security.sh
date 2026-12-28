#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Security/robustness regression tests for inference-translator:
#  - /entrainement --train must NEVER go through a shell: a hostile
#    --out/--cache/--topology value must not create a marker file
#    (the trainer runs via fork/execvp since the system() fix);
#  - the GTD workflow commands (/inbox ...) must pass their argument
#    as ONE quoted shell word: ';', '$()', backticks, '|' in the text
#    must never reach /bin/sh (regression: cmd_workflow injection);
#  - /entrainement --cron EXPR must not be injectable through the
#    crontab system() command;
#  - /db get / /db put must emit valid JSON on the /db line protocol
#    even with quotes / SQL metacharacters in the arguments;
#  - hostile prompts must yield exactly ONE valid JSON request and a
#    living engine, never a crash or a hang;
#  - scripts/*.py must fail cleanly (no traceback) on hostile .nn
#    files, hostile --topology, SQL-injection --name and hostile
#    release index.json.
# Portable: runs the file-backed --root engine on any POSIX host.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
BIN="${1:-$HERE/../src/inference-translator}"
CLIENT="${2:-$HERE/../src/inference}"
SCRIPTS="$HERE/../scripts"
FAIL=0
ROOT=""
PID=""

say() { printf '%s\n' "$*"; }
fail() { say "test_security: FAIL: $*"; FAIL=1; }
cleanup() {
    [ -n "$PID" ] && kill "$PID" 2>/dev/null
    [ -n "$ROOT" ] && rm -rf "$ROOT"
    return 0
}
trap cleanup EXIT INT TERM

if [ ! -x "$BIN" ]; then
    say "test_security: SKIP: $BIN not built"
    exit 77
fi
"$BIN" --help 2>/dev/null | grep -q -- '--root' \
    || { say "test_security: SKIP: no --root support"; exit 77; }

ROOT=$(mktemp -d /tmp/inf-sec-XXXXXX)
"$BIN" --root "$ROOT" >/dev/null 2>&1 &
PID=$!
i=0
until [ -e "$ROOT/request" ]; do
    i=$((i + 1)); [ "$i" -ge 100 ] && { say "SKIP: engine did not start"; exit 77; }
    sleep 0.1
done

# cmd <line>: write one command on the prompt node, wait for the answer
cmd() {
    printf '%s\n' "$1" > "$ROOT/prompt" 2>/dev/null
    i=0
    while [ "$i" -lt 100 ]; do
        sleep 0.1
        kill -0 "$PID" 2>/dev/null || { fail "engine died on: $1"; return 1; }
        grep -q . "$ROOT/request" 2>/dev/null && { cat "$ROOT/request"; return 0; }
        i=$((i + 1))
    done
    fail "timeout on: $1"
    return 1
}

# --- 1. shell injection regression in /entrainement --train ------------
rm -f /tmp/gnuai-pwned
cmd '/entrainement --train --epochs 1 --out /tmp/m"; touch /tmp/gnuai-pwned; "' >/dev/null
cmd '/entrainement --train --epochs 1 --topology 2,2,1;touch /tmp/gnuai-pwned' >/dev/null
cmd '/entrainement --train --epochs 1 --cache $(touch /tmp/gnuai-pwned)' >/dev/null
[ -e /tmp/gnuai-pwned ] && fail "SHELL INJECTION: /tmp/gnuai-pwned was created"

# --- 2. hostile prompts: readable answer, engine alive ------------------
cmd '/reply "; rm -rf /; "' >/dev/null
cmd '/reply '"$(python3 -c 'print("A"*70000)')" >/dev/null
cmd "$(printf '/reply \x01\x02\xff\xfe')" >/dev/null
cmd '/entrainement --train --epochs -5' >/dev/null
cmd '/nonexistent-command' >/dev/null
kill -0 "$PID" 2>/dev/null || fail "engine died on hostile input"

# --- 2b. hostile prompts must render exactly ONE valid JSON request -----
# Each hostile prompt is written to the prompt node; the request node must
# afterwards hold a single line that parses as JSON, and the engine must
# stay alive.  Bounded polling (never a hang).
prompt_json_ok() { # <label> <prompt-file>
    cp "$2" "$ROOT/prompt" 2>/dev/null
    i=0
    while [ "$i" -lt 40 ]; do
        sleep 0.1
        kill -0 "$PID" 2>/dev/null || { fail "engine died on prompt: $1"; return 1; }
        if [ -s "$ROOT/request" ]; then
            if python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); assert isinstance(d,dict) and "prompt" in d and "urls" in d' "$ROOT/request" 2>/dev/null \
               && [ "$(wc -l < "$ROOT/request")" -le 1 ]; then
                return 0
            fi
        fi
        i=$((i + 1))
    done
    fail "request not valid single-line JSON for prompt: $1"
    return 1
}
P=$ROOT/prompts
mkdir -p "$P"
printf '%s' '{"a":{"a":{"a":{"a":1}}}} deep nesting {"unclosed' > "$P/nest"
printf '/reply \xff\xfe\x01\x02 invalid utf-8 and controls' > "$P/utf8"
printf '%%s%%s%%s%%s%%n%%n format string' > "$P/fmt"
printf 'http://%s.example.com/ path with spaces and "quotes"; rm -rf /' "$(python3 -c 'print("a"*5000)')" > "$P/url"
python3 -c 'import sys; sys.stdout.write("http://h/ " * 40)' > "$P/manyurls"
printf 'a\x00b NUL-adjacent bytes \x00\x01' > "$P/nul"
printf '%s' '{"dup":1,"dup":2,"dup":3} duplicate keys' > "$P/dup"
for f in nest utf8 fmt url manyurls nul dup; do
    prompt_json_ok "$f" "$P/$f"
done
kill -0 "$PID" 2>/dev/null || fail "engine died on hostile prompt batch"

# --- 3. client batch mode: command injection + hostile arguments ---------
if [ -x "$CLIENT" ]; then
    C=$ROOT/cli
    mkdir -p "$C/home" "$C/tree/inference"
    printf 'idle' > "$C/tree/inference/status"
    : > "$C/tree/db"
    cat > "$C/home/launch_inference.py" <<'EOF'
import sys
print("LAUNCH", sys.argv[1:])
EOF
    printf '%s\n' '{"source_url":"t://x","http_status":200,"content":"exemple gpt: bonjour","checksum":"00"}' > "$C/cache.ndjson"
    : > "$C/hist"

    run_client() { # <batch-file> ; rc in RC, output in $C/last.out
        # INFERENCE_PSQL_DB points at a nonexistent database so the psql
        # fallback of db_load_records fails fast instead of scanning a
        # real (possibly huge) local cluster during the test.
        HOME="$C/home" NO_COLOR=1 INFERENCE_TRAINING="$C/cache.ndjson" \
        INFERENCE_DRAFT="$C/draft" INFERENCE_PREV="$C/prev" \
        INFERENCE_PSQL_DB=inf_sec_no_such_db \
            timeout 20 "$CLIENT" \
            --mount "$C/tree/inference" --db "$C/tree/db" \
            --orchestrate "$C/tree/orch" --history "$C/hist" \
            --batch "$1" > "$C/last.out" 2>&1
        RC=$?
    }
    check_client_rc() { # <label>
        if [ "$RC" -ne 0 ]; then
            fail "client $1: rc=$RC (want 0; 124=hang, >=128=crash)"
        fi
    }

    # 3a. GTD workflow argument must be one quoted shell word
    rm -f "$C"/pwned*
    cat > "$C/in1" <<'EOF'
/inbox hello; touch PWNED1; #
/inbox $(touch PWNED2)
/inbox `touch PWNED3`
/projet nom | touch PWNED4
/url http://x/ && touch PWNED5
/casquette r ' && touch PWNED6
/quit
EOF
    sed -i "s|PWNED|$C/pwned|g" "$C/in1"
    run_client "$C/in1"
    check_client_rc "GTD-injection"
    ls "$C"/pwned* >/dev/null 2>&1 && fail "SHELL INJECTION via GTD workflow arg: $(ls "$C"/pwned*)"
    # the stub must have received the metacharacters as LITERAL text
    grep -qF 'hello; touch' "$C/last.out" || fail "GTD arg mangled (metachars not passed literally)"

    # 3b. --cron expression must not break out of the crontab command
    printf 'https://example.org\n' > "$C/list.txt"
    rm -f "$C"/pwned*
    cat > "$C/in2" <<EOF
/entrainement --from $C/list.txt --cron "'; touch $C/pwned7; '"
/entrainement --from $C/list.txt --cron "\$(touch $C/pwned8)"
/quit
EOF
    run_client "$C/in2"
    check_client_rc "cron-injection"
    ls "$C"/pwned* >/dev/null 2>&1 && fail "SHELL INJECTION via --cron expr: $(ls "$C"/pwned*)"

    # 3c. /db get with a quote in the table name: the request written to
    #     the db node must stay valid JSON (no request-structure injection)
    : > "$C/tree/db"
    cat > "$C/in3" <<EOF
/db get x", "limit": 999999, "evil": "
/db put feedback '"; drop table training_data; --' 'contenu "quoted" \$(touch $C/pwned9) \\ backslash'
/quit
EOF
    run_client "$C/in3"
    check_client_rc "db-injection"
    ls "$C"/pwned* >/dev/null 2>&1 && fail "SHELL INJECTION via /db put content"
    python3 - "$C/tree/db" <<'EOF' || fail "/db line protocol broken by hostile /db get|put args"
import json, sys
lines = [l for l in open(sys.argv[1], errors='replace').read().splitlines() if l.strip()]
assert lines, 'no request lines written to the db node'
for l in lines:
    json.loads(l)   # every line must be one valid JSON object
EOF

    # 3d. hostile batch lines: very long, invalid UTF-8, format strings,
    #     negative/huge counts, unknown commands — rc 0, no hang
    {
        python3 -c 'import sys; sys.stdout.write("/reply " + "A"*70000 + "\n")'
        printf '/reply \xff\xfe\x01\x02\x00-adjacent\n'
        printf '/reply %%s%%s%%s%%n%%n%%n\n'
        printf '/conversation 99999999999999999999\n'
        printf '/conversation -5\n'
        printf '/crawl http://127.0.0.1:1/ -99 99999999\n'
        printf '/task ; rm -rf /\n'
        printf '/entrainement --train --epochs 1 --out %s/o.nn --topology "2,2,1; touch %s/pwned10"\n' "$C" "$C"
        printf '/nonexistent `id` $(id) | &\n'
        printf '/quit\n'
    } > "$C/in4"
    rm -f "$C"/pwned*
    run_client "$C/in4"
    check_client_rc "hostile-batch"
    ls "$C"/pwned* >/dev/null 2>&1 && fail "SHELL INJECTION via --topology in batch"
else
    say "test_security: NOTE: $CLIENT not built, client section skipped"
fi

# --- 4. python scripts: hostile .nn / --topology / --name / index.json --
if command -v python3 >/dev/null 2>&1 && [ -f "$SCRIPTS/train-from-db.py" ]; then
    PY=$ROOT/py
    mkdir -p "$PY/stubbin"
    # stub psql: logs every SQL statement, answers canned rows
    cat > "$PY/stubbin/psql" <<EOF
#!/bin/sh
printf '%s\n' "\$*" >> "$PY/psql.log"
case "\$*" in
  *payload*) echo "1|\\\\x\$(od -An -tx1 "$PY/cand.nn" 2>/dev/null | tr -d ' \n')" ;;
  *training_data*) cat "$PY/cache.ndjson" 2>/dev/null ;;
  *eval_runs*) echo '1|1.0|0.5|1.0|hold' ;;
  *from\\ models*) echo 1 ;;
  *) echo 0 ;;
esac
EOF
    chmod +x "$PY/stubbin/psql"
    python3 - "$PY" "$SCRIPTS" <<'EOF'
import json, struct, sys, importlib.util
py, scripts = sys.argv[1], sys.argv[2]
# one valid training record in the cache
inner = json.dumps({"input": "ab", "output": [0.5]})
rec = {"table": "training_data", "row": {"id": 1, "source_url": "t://x",
       "content": inner, "checksum": "00"}}
open(py + '/cache.ndjson', 'w').write(json.dumps(rec) + '\n')
# a valid candidate model, via the trainer's own writer
spec = importlib.util.spec_from_file_location('tfd', scripts + '/train-from-db.py')
tfd = importlib.util.module_from_spec(spec); spec.loader.exec_module(tfd)
tfd.write_nn(py + '/cand.nn', [2, 2, 1], tfd.MLP([2, 2, 1]))
# hostile .nn files
open(py + '/trunc.nn', 'wb').write(b'NEUR')
open(py + '/v3.nn', 'wb').write(struct.pack('<IH', 0x4E455552, 3) + b'\0' * 100)
open(py + '/huge.nn', 'wb').write(struct.pack('<IH', 0x4E455552, 2) + b'\x08\x00'
      + struct.pack('<8H', *([65535] * 8)) + b'\0' * 40)
open(py + '/badmagic.nn', 'wb').write(b'XXXX' + b'\0' * 200)
open(py + '/inconsistent.nn', 'wb').write(struct.pack('<IH', 0x4E455552, 2)
      + b'\x02\x00' + struct.pack('<8H', 2, 2, 1, 0, 0, 0, 0, 0)
      + struct.pack('<HH', 2, 1) + b'\0\0' + struct.pack('<f', -80.0) + b'\0' * 4
      + struct.pack('<QQQ', 999, 999, 999) + b'\0' * 64)
EOF

    run_py() { # <label> <args...>
        label=$1; shift
        rm -f "$PY/psql.log"
        PATH="$PY/stubbin:$PATH" timeout 25 python3 "$@" > "$PY/out" 2>&1
        RC=$?
        if [ "$RC" -eq 124 ]; then fail "$label: HANG (timeout)"; return 1; fi
        if grep -q 'Traceback' "$PY/out"; then fail "$label: python traceback on hostile input"; return 1; fi
        return 0
    }

    for n in trunc v3 huge badmagic inconsistent; do
        run_py "train-from-db --init $n.nn" "$SCRIPTS/train-from-db.py" \
            --init "$PY/$n.nn" --cache "$PY/cache.ndjson" --epochs 1 \
            --out "$PY/o.nn" || true
    done
    for t in '999999999,2,1' '0,2,1' 'a,b,c' '1,2,3,4,5,6,7,8,9'; do
        run_py "train-from-db --topology $t" "$SCRIPTS/train-from-db.py" \
            --topology "$t" --cache "$PY/cache.ndjson" --epochs 1 \
            --out "$PY/o.nn" || true
    done

    # SQL injection via --name must reach psql SQL-escaped (q())
    SQLI="x', 1, 1, 1, 1, 1, 'y', 1, 'promote')-- -"
    run_py "evaluate-model --name SQLi" "$SCRIPTS/evaluate-model.py" \
        --candidate "$PY/cand.nn" --name "$SQLI" --record || true
    if [ -f "$PY/psql.log" ]; then
        # raw injection would contain "'y', 1," with SINGLE quotes;
        # the escaped form has ''y'', 1, (doubled quotes)
        grep -a 'eval_runs\|from models' "$PY/psql.log" | grep -qF "'y', 1," \
            && fail "SQL INJECTION: raw --name payload reached psql unescaped"
        grep -a 'eval_runs\|from models' "$PY/psql.log" | grep -q "''" \
            || fail "expected SQL-escaped (doubled quotes) --name in psql log"
    fi
    run_py "promote-model --name SQLi" "$SCRIPTS/promote-model.py" \
        --name "$SQLI" --dry-run || true
    if [ -f "$PY/psql.log" ]; then
        grep -a 'eval_runs\|from models' "$PY/psql.log" | grep -qF "'y', 1," \
            && fail "SQL INJECTION: raw --name payload reached psql unescaped (promote)"
    fi

    # hostile release index.json: traversal artifact, malformed entries,
    # SQLi repo name — all must fail cleanly, never a traceback
    python3 - "$PY" <<'EOF'
import json, hashlib, os, sys
py = sys.argv[1]
os.makedirs(py + '/rel', exist_ok=True)
h = hashlib.sha256(b'x').hexdigest()
open(py + '/rel/a.bin', 'wb').write(b'x')
open(py + '/rel/a.bin.sha256', 'w').write(h + '  a.bin\n')
name = "x' or '1'='1; drop table ingest_jobs;-- "
idx = {"releases": [
    "not-a-dict",
    {"version": "9.9.9"},
    {"name": "ok", "version": "1.0.0", "artifact": "../../../etc/passwd", "sha256": h},
    {"name": name, "version": "1.0.0", "artifact": "a.bin", "sha256": h},
]}
open(py + '/rel/index.json', 'w').write(json.dumps(idx))
open(py + '/sqli_name', 'w').write(name)
EOF
    rm -f "$PY/psql.log"
    PATH="$PY/stubbin:$PATH" timeout 25 python3 "$SCRIPTS/ingest-release.py" \
        --dir "$PY/rel" --repo ok --allow-unsigned > "$PY/out" 2>&1
    RC=$?
    { [ "$RC" -ne 124 ] && ! grep -q 'Traceback' "$PY/out" \
      && grep -q 'refusing unsafe artifact' "$PY/out"; } \
        || fail "ingest-release: hostile index.json not rejected cleanly (rc=$RC)"
    rm -f "$PY/psql.log"
    NAME=$(cat "$PY/sqli_name")
    PATH="$PY/stubbin:$PATH" timeout 25 python3 "$SCRIPTS/ingest-release.py" \
        --dir "$PY/rel" --repo "$NAME" --allow-unsigned > "$PY/out" 2>&1
    RC=$?
    { [ "$RC" -ne 124 ] && ! grep -q 'Traceback' "$PY/out"; } \
        || fail "ingest-release: SQLi repo name crashed/hung (rc=$RC)"
    if [ -f "$PY/psql.log" ]; then
        grep -aq 'drop table' "$PY/psql.log" && ! grep -aq "''" "$PY/psql.log" \
            && fail "SQL INJECTION: raw repo name reached psql unescaped (ingest)"
    fi
else
    say "test_security: NOTE: python3 or scripts/ missing, python section skipped"
fi

if [ "$FAIL" = 0 ]; then
    say "test_security: OK"
    exit 0
fi
exit 1
