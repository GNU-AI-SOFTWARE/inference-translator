#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Security/robustness regression tests for inference-translator:
#  - /entrainement --train must NEVER go through a shell: a hostile
#    --out/--cache/--topology value must not create a marker file
#    (the trainer runs via fork/execvp since the system() fix);
#  - hostile prompts must get a readable answer, never a crash.
# Portable: runs the file-backed --root engine on any POSIX host.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
BIN="${1:-$HERE/../src/inference-translator}"
FAIL=0
ROOT=""
PID=""

say() { printf '%s\n' "$*"; }
fail() { say "test_security: FAIL: $*"; FAIL=1; }
cleanup() {
    [ -n "$PID" ] && kill "$PID" 2>/dev/null
    [ -n "$ROOT" ] && rm -rf "$ROOT"
    rm -f /tmp/gnuai-pwned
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

if [ "$FAIL" = 0 ]; then
    say "test_security: OK"
    exit 0
fi
exit 1
