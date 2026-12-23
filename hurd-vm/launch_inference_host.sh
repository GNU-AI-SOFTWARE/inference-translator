#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# launch_inference_host.sh — host (Debian GNU/Linux) equivalent of
# launch_inference.py: instead of mounting Hurd translators with
# settrans, it serves the same nodes as file pairs pumped by the
# portable binaries, then execs the `inference` client.
#
# NOTE: bash is required for readline arrow-key history (read -e).
# If launched via `sh script.sh` (dash), re-exec with bash automatically.

# Re-exec under bash if we're not already bash (e.g. invoked as `sh launch...`)
if [ -z "${BASH_VERSION:-}" ]; then
    exec bash "$0" "$@"
fi
#
# Usage:
#   sh launch_inference_host.sh                 # interactive client
#   sh launch_inference_host.sh --batch - <<EOF # batch commands
#   /submit
#   /entrainement --from /path/data.ndjson
#   /reply bonjour
#   /quit
#   EOF
#
# Options: --src-root DIR (default /home/claire/GNU-AI),
#          --work DIR (default mktemp), --keep (do not cleanup).
# All extra args are passed to the inference client.

set -u
PIDS=""
SRC_ROOT=/home/claire/GNU-AI
WORK=""
KEEP=0
LOAD_HF=0
SINGLE=0
while [ $# -gt 0 ]; do
    case "$1" in
        --src-root) SRC_ROOT=$(cd "$2" && pwd); shift 2;;
        --work) WORK=$2; shift 2;;
        --keep) KEEP=1; shift;;
        --load-hf) LOAD_HF=1; shift;;
        --single) SINGLE=1; shift;;
        *) break;;
    esac
done

# --- multi-instance: one lock per user (multi-utilisateur) -------------
# Default: each uid gets its own lock, so claire/marie/coralie/root can run
# their own stack concurrently (each with its own work dir + PG port).
# --single restores the old global singleton; GNUAI_LAUNCH_LOCK overrides
# the lock path (used by tests). Locks live in a world-writable dir and are
# created 0666 (umask 000) so root (possibly uid-squashed) can take them too.
if [ -n "${GNUAI_LAUNCH_LOCK:-}" ]; then
    LOCK=$GNUAI_LAUNCH_LOCK
elif [ "$SINGLE" = 1 ]; then
    LOCK=/run/lock/gnuai-host.launch.lock
else
    LOCK=/run/lock/gnuai-host.$(id -u).launch.lock
fi
if ! (umask 000; exec 9>>"$LOCK") 2>/dev/null; then
    LOCK=/tmp/gnuai-host.$(id -u).launch.lock
    (umask 000; exec 9>>"$LOCK") 2>/dev/null || LOCK="${TMPDIR:-/tmp}/gnuai-host.$(id -u).$$.lock"
fi
exec 9>>"$LOCK" || { echo "launch_inference_host.sh: cannot create lock $LOCK" >&2; exit 1; }
chmod 666 "$LOCK" 2>/dev/null
if ! flock -n 9; then
    echo "launch_inference_host.sh: already running for uid $(id -u) (lock $LOCK; use --single or GNUAI_LAUNCH_LOCK for another instance)" >&2
    exit 1
fi

INF_BIN=$SRC_ROOT/inference-translator/src/inference
ENG_BIN=$SRC_ROOT/inference-translator/src/inference-translator
ORC_BIN=$SRC_ROOT/orchestrator-translator/src/orchestrator-translator
DB_BIN=$SRC_ROOT/data-base-translator/src/db-translator
for b in "$INF_BIN" "$ENG_BIN" "$ORC_BIN" "$DB_BIN"; do
    [ -x "$b" ] || { echo "missing binary: $b (run make in each repo)" >&2; exit 1; }
done

[ -n "$WORK" ] || WORK=$(mktemp -d /tmp/gnuai-host.XXXXXX)
mkdir -p "$WORK/llms"
cleanup() {
    [ "$KEEP" = 1 ] && return 0
    [ -n "${PIDS:-}" ] && kill $PIDS 2>/dev/null
    if [ -n "${PGBIN:-}" ] && [ -d "$WORK/cluster" ]; then
        ${PGAS:-} "$PGBIN/pg_ctl" -D "$WORK/cluster" stop -m immediate >/dev/null 2>&1
    fi
    [ "$KEEP" = 0 ] && rm -rf "$WORK"
    flock -u 9 2>/dev/null
    [ "$KEEP" = 0 ] && rm -f "$LOCK" 2>/dev/null
}
trap cleanup EXIT INT TERM

# --- disposable PostgreSQL cluster (free port, like e2e-env) --------
# initdb/postgres refuse to run as root: when launched as root, run the
# throwaway cluster as the 'postgres' OS user (sudo -u postgres) and make
# the work dir traversable. The TCP conninfo uses trust auth anyway.
PGBIN=$(ls -d /usr/lib/postgresql/*/bin 2>/dev/null | tail -1)
CI=""
PGAS=""
if [ "$(id -u)" = 0 ] && command -v sudo >/dev/null 2>&1 && id postgres >/dev/null 2>&1; then
    PGAS="sudo -u postgres"
    chmod 777 "$WORK" 2>/dev/null
fi
if [ -n "$PGBIN" ]; then
    PGPORT=$(python3 -c 'import socket
s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')
    mkdir -p "$WORK/pgsock"
    [ -n "$PGAS" ] && chmod 777 "$WORK/pgsock" 2>/dev/null
    LC_ALL=C $PGAS "$PGBIN/initdb" -D "$WORK/cluster" -U gnuai -A trust --no-locale >/dev/null 2>&1 \
        || { echo "initdb failed" >&2; exit 1; }
    $PGAS "$PGBIN/pg_ctl" -D "$WORK/cluster" -l "$WORK/pg.log" \
        -o "-c listen_addresses=127.0.0.1 -p $PGPORT -k $WORK/pgsock" -w start >/dev/null 2>&1 \
        || { echo "pg_ctl start failed" >&2; exit 1; }
    "$PGBIN/createdb" -h 127.0.0.1 -p "$PGPORT" -U gnuai gnuai >/dev/null 2>&1
    CI="host=127.0.0.1 port=$PGPORT user=gnuai dbname=gnuai"
fi
STORAGE=mem
[ -n "$CI" ] && STORAGE="dbexec:$DB_BIN"

# --load-hf: bulk-load all HuggingFace training data into this cluster
if [ "$LOAD_HF" = 1 ] && [ -n "$CI" ] && [ -d "$SRC_ROOT/hf-data" ]; then
    python3 - "$CI" "$SRC_ROOT/hf-data" <<'PYEOF'
import csv, glob, hashlib, io, json, os, subprocess, sys
ci, hf = sys.argv[1], sys.argv[2]
env = dict(os.environ)
for kv in ci.split():
    k, v = kv.split("=", 1)
    env["PG" + k.upper()] = v
def stream_json_array(path):
    dec = json.JSONDecoder()
    buf = open(path, errors="replace").read()
    i = buf.find("[")
    if i < 0: return
    i += 1; n = len(buf)
    while i < n:
        while i < n and buf[i] in " \t\r\n,": i += 1
        if i >= n or buf[i] == "]": return
        try: obj, j = dec.raw_decode(buf, i)
        except json.JSONDecodeError: return
        i = j; yield obj
def rows(path):
    ext = os.path.splitext(path)[1]
    src = "hf://local/" + os.path.basename(path)
    if ext in (".ndjson", ".jsonl"):
        for line in open(path, errors="replace"):
            line = line.strip()
            if not line: continue
            try: yield src, json.loads(line)
            except Exception: continue
    elif ext == ".json":
        yield from ((src, o) for o in stream_json_array(path))
    elif ext == ".parquet":
        try:
            import pyarrow.parquet as pq
            t = pq.read_table(path)
        except Exception:
            return
        for b in t.to_batches():
            for r in b.to_pylist(): yield src, r
def q(s):
    b = io.StringIO(); csv.writer(b, quoting=csv.QUOTE_ALL).writerow([s])
    return b.getvalue().rstrip("\r\n")
p = subprocess.Popen(["psql", "-q", "-c",
    "COPY training_data (source_url, http_status, content, checksum) FROM STDIN WITH (FORMAT csv)"],
    stdin=subprocess.PIPE, text=True, env=env)
seen = set(); n = 0
for path in sorted(glob.glob(hf + "/*")):
    for src, obj in rows(path):
        c = obj.get("content") if isinstance(obj, dict) else None
        c = str(c) if c is not None else json.dumps(obj, ensure_ascii=False)
        cs = hashlib.sha256(c.encode()).hexdigest()
        if cs in seen: continue
        seen.add(cs)
        p.stdin.write(f"{q(src)},{q('200')},{q(c)},{q(cs)}\n"); n += 1
p.stdin.write("\\.\n"); p.stdin.close(); p.wait()
print(f"--load-hf: {n} rows loaded", file=sys.stderr)
PYEOF
fi

# --- node file pairs + pumps ------------------------------------------
: > "$WORK/db.in";        : > "$WORK/db.out"
: > "$WORK/orchestrate.in"; : > "$WORK/orchestrate.out"
( exec 9>&-; tail -f "$WORK/db.in" | "$DB_BIN" --conninfo "$CI" >> "$WORK/db.out" 2>/dev/null ) & PIDS="$PIDS $!"
( exec 9>&-; tail -f "$WORK/orchestrate.in" | "$ORC_BIN" --no-mount \
    --instances "dir:$WORK/llms" --nodes 4 --fleet 32 --min-instances 4 \
    --storage "$STORAGE" ${CI:+--conninfo "$CI"} >> "$WORK/orchestrate.out" 2>/dev/null ) & PIDS="$PIDS $!"

# scripted llm instances (canned neuron answer)
printf 'Output:\n[0]: 0.5\n[1]: 0.5\nLLM generation (last):\n  reponse stub\n' > "$WORK/answer.txt"
i=1
while [ $i -le 32 ]; do
    : > "$WORK/llms/llm$i.in"
    cp "$WORK/answer.txt" "$WORK/llms/llm$i.out"
    ( exec 9>&-; in="$WORK/llms/llm$i.in"; out="$WORK/llms/llm$i.out"; n=0
      while :; do
        lines=$(wc -l < "$in" 2>/dev/null | tr -d ' '); [ -z "$lines" ] && lines=0
        if [ "$lines" -gt "$n" ]; then n=$lines; cp "$WORK/answer.txt" "$out"; fi
        sleep 0.05
      done ) & PIDS="$PIDS $!"
    i=$((i + 1))
done

# --- the /inference node engine (portable --root mode) -----------------
mkdir -p "$WORK/inference"
exec 9>&-; "$ENG_BIN" --root "$WORK/inference" >/dev/null 2>&1 & PIDS="$PIDS $!"
sleep 1

# /reply reads the training cache: default to the full HuggingFace
# cache when present so a fresh host session answers immediately.
if [ -z "${INFERENCE_TRAINING:-}" ]; then
    for c in /tmp/hf-full-cache.ndjson \
             $SRC_ROOT/hf-data/training-cache.ndjson \
             $HOME/.inference-training.ndjson; do
        if [ -s "$c" ]; then
            export INFERENCE_TRAINING=$c
            echo "training cache: $INFERENCE_TRAINING" >&2
            break
        fi
    done
fi

# --- $PS_PROMPT: colored timestamp + CPU/RAM/DISK + neuron dots -------
gnuai_prompt() {
    local ts cpu mem disk dots i online
    ts=$(date '+%H:%M:%S')
    grep '^cpu ' /proc/stat > "$WORK/stat1"
    sleep 0.2
    grep '^cpu ' /proc/stat > "$WORK/stat2"
    cpu=$(awk 'NR==FNR{u1=$2+$3+$4+$5+$6+$7+$8; i1=$5+$6+$7+$8; next} {u=$2+$3+$4+$5+$6+$7+$8; i=$5+$6+$7+$8; d=u-u1; if (d>0) printf "%.1f", (1-(i-i1)/d)*100; else printf "0.0"}' "$WORK/stat1" "$WORK/stat2" 2>/dev/null)
    mem=$(awk '/MemTotal/{t=$2} /MemAvailable/{a=$2} END{printf "%d/%d", (t-a)/1024, t/1024}' /proc/meminfo)
    disk=$(df -h / | awk 'NR==2{print $3"/"$2" ("$5")"}')
    online=$(ls "$WORK/llms"/llm*.in 2>/dev/null | wc -l | tr -d ' ')
    printf '\033[36m%s\033[0m \033[33mCPU %s%%\033[0m \033[32mRAM %s Mio\033[0m \033[35mDISK %s\033[0m \033[31mneurones %s\033[0m\n' "$ts" "$cpu" "$mem" "$disk" "$online"
}
gnuai_sep() {
    # fill the dashes up to the terminal width (the frame edge)
    local w=${COLUMNS:-$(tput cols 2>/dev/null)}
    case "$w" in ''|*[!0-9]*) w=150;; esac
    [ "$w" -lt 20 ] && w=20
    local line=""
    while [ ${#line} -lt "$w" ]; do line="${line}-"; done
    printf '%.*s\n' "$w" "$line"
}
export PS_PROMPT='$(gnuai_prompt)>'
PS1='$(gnuai_prompt)> '
export PS1

echo "GNU AI host stack up: work=$WORK storage=$STORAGE" >&2
echo "nodes: $WORK/inference $WORK/db $WORK/orchestrate (file pairs)" >&2

# --- formatage de la réponse du client ---------------------------------
# Réindente proprement un bloc de code (unité 4 espaces/niveau, sans
# espaces de fin de ligne) et déplie le champ "output" d'un JSON
# d'entraînement (comme format_answer/_reindent_code de launch_inference.py).
# Le code python est passé via -c (variable) : PAS de heredoc sur stdin,
# sinon le heredoc remplacerait le flux du client et la réponse serait perdue.
read -r -d '' FMT_PY <<'PYEOF' || true
import sys, re, json, textwrap

def reindent(code):
    code = textwrap.dedent(code)
    lines = [l.rstrip() for l in code.splitlines()]
    indents = sorted({len(l) - len(l.lstrip()) for l in lines
                      if l.strip() and len(l) > len(l.lstrip())})
    niveaux = {w: 4 * (i + 1) for i, w in enumerate(indents)}
    out = []
    for l in lines:
        if not l.strip():
            if out and out[-1] == "":
                continue
            out.append("")
            continue
        w = len(l) - len(l.lstrip())
        out.append(" " * niveaux.get(w, 0) + l.strip())
    while out and out[0] == "":
        out.pop(0)
    while out and out[-1] == "":
        out.pop()
    return "\n".join(out)

CODE_KW = ("def ", "class ", "import ", "from ", "if ", "elif ", "else:",
           "for ", "while ", "return ", "try:", "with ", "@", "print(", "#")

def looks_code(t):
    nv = [l for l in t.splitlines() if l.strip()]
    if not nv:
        return False
    if t.lstrip().startswith(('"""', "'''")):
        return True
    if nv[0].strip().startswith(CODE_KW):
        return True
    cl = re.findall(r"^(?:def |class |import |from |if __name__|@|\S.* = \{|\S.* = \[)", t, re.M)
    return len(cl) >= max(2, len(nv) // 2)

lines = sys.stdin.read().splitlines()
i = 0
while i < len(lines):
    l = lines[i]
    print(l)
    if "réponse (ancrée" in l or "💬" in l:
        j = i + 1
        # séparateur de tirets éventuel entre l'étiquette et la réponse
        if j < len(lines) and lines[j].strip() and set(lines[j].strip()) == {"-"}:
            print(lines[j])
            j += 1
        text = "\n".join(lines[j:])
        stripped = text.strip()
        if stripped.startswith("{"):
            # extraction tolérante : le client C tronque la réponse à
            # 2000 car., le JSON peut donc être incomplet -> json.loads
            # échoue ; on scanne alors le champ "output" à la main.
            def unescape(s):
                out = []
                i = 0
                while i < len(s):
                    if s[i] == "\\" and i + 1 < len(s):
                        c = s[i + 1]
                        out.append({"n": "\n", "t": "\t", "r": "\r",
                                    '"': '"', "\\": "\\", "/": "/"}.get(c, c))
                        i += 2
                    else:
                        out.append(s[i])
                        i += 1
                return "".join(out)

            def champ_json(src, cle):
                m = re.search(r'"' + cle + r'"\s*:\s*"', src)
                if not m:
                    return None
                i = m.end()
                buf = []
                while i < len(src):
                    if src[i] == "\\" and i + 1 < len(src):
                        buf.append(src[i:i + 2])
                        i += 2
                        continue
                    if src[i] == '"':
                        break
                    buf.append(src[i])
                    i += 1
                return unescape("".join(buf))

            obj = None
            try:
                obj = json.loads(stripped)
            except Exception:
                obj = None
            if isinstance(obj, dict):
                if obj.get("instruction"):
                    print("  # " + str(obj["instruction"]) + "\n")
                text = str(obj.get("output") or obj.get("response")
                           or obj.get("RESPONSE") or text)
            else:
                instr = champ_json(stripped, "instruction") \
                    or champ_json(stripped, "INSTRUCTION")
                if instr:
                    print("  # " + instr + "\n")
                outp = champ_json(stripped, "output") \
                    or champ_json(stripped, "response") \
                    or champ_json(stripped, "RESPONSE")
                if outp:
                    text = outp
        # dé-échappe les séquences JSON littérales (\n, \t, \", \\) :
        # les contenus du cache arrivent parfois avec des \n échappés
        if "\\n" in text or "\\t" in text or '\\"' in text:
            text = text.replace("\\n", "\n").replace("\\t", "\t") \
                       .replace('\\"', '"').replace("\\\\", "\\")
        if looks_code(text):
            print("  " + reindent(text).replace("\n", "\n  "))
        else:
            print("\n".join(("  " + b) if b.strip() else "" for b in text.splitlines()))
        break
    i += 1
PYEOF

format_client_output() {
    python3 -c "$FMT_PY"
}

# --- run the client ----------------------------------------------------
# --batch: one shot.  Interactive: a shell loop so $PS_PROMPT (stats +
# neuron dots) is displayed before each command.
# --history: shared persistent history file so each batch invocation
# reloads prior commands (fix: history was lost between run_one calls
# because each line spawned a fresh `inference --batch -` process).
HISTFILE="${INFERENCE_HISTORY:-$HOME/.history}"
# Chaînage logique des prompts, par session hôte : chaque processus client
# one-shot (un par ligne) reprend le prompt précédent via $WORK/prev et
# conserve son brouillon dans $WORK/draft — le nouveau prompt inclut
# toujours l'ancien, pour un processus évolutif.
export INFERENCE_PREV="${INFERENCE_PREV:-$WORK/prev}"
export INFERENCE_DRAFT="${INFERENCE_DRAFT:-$WORK/draft}"
CLIENT_ARGS="--mount $WORK/inference --db $WORK/db --orchestrate $WORK/orchestrate --history $HISTFILE"
# $PS_PROMPT display per command: stats line, dashed separator, the
# client answer.  The trailing '> ' prompt is printed by the CALLER
# (the interactive loop), not here — otherwise it doubles up.
run_one() {
    [ -n "$1" ] || return 0          # empty line: no prompt block at all
    printf '%s\n' "$1" | "$INF_BIN" $CLIENT_ARGS --batch - 2>/dev/null | format_client_output
    # remet le $PS_PROMPT complet après la requête :
    # stats fraîches + séparateur plein cadre
    printf '%s\n' "$(gnuai_prompt)"
    gnuai_sep
}
if [ $# -gt 0 ] && [ "$1" = "--batch" ]; then
    shift
    if [ $# -eq 0 ] || [ "$1" = "-" ]; then
        while IFS= read -r line; do
            run_one "$line"
            case "$line" in /quit|/exit) exit 0;; esac
        done
        exit 0
    fi
    # batch from a file: one shot, prompt around the whole run
    printf '%s\n' "$(gnuai_prompt)"
    gnuai_sep
    "$INF_BIN" $CLIENT_ARGS --batch "$@"
    rc=$?
    printf '%s\n' "$(gnuai_prompt)"
    gnuai_sep
    printf '> '
    exit $rc
fi
printf '%s\n' "$(gnuai_prompt)"
gnuai_sep
# (the '> ' prompt is emitted by read -p inside the loop below)
# Bash history for the shell loop: ↑/↓ recall across lines AND sessions.
# We are guaranteed to be under bash here (re-exec guard at the top).
export HISTFILE="${INFERENCE_HISTORY:-$HOME/.history}"
export HISTSIZE=1000
history -a 2>/dev/null
# read -p: readline's OWN prompt — backspace at position 0 can never erase it
# (unlike printf '> ' which readline doesn't know about).
while IFS= read -r -e -p '> ' line; do
    [ -n "$line" ] && history -s "$line" 2>/dev/null
    run_one "$line"
    case "$line" in /quit|/exit) break;; esac
done
history -w 2>/dev/null
