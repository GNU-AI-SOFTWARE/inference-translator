#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Phase 5.1 acceptance: the CLI data-center commands /conversation and
# /stats (DC block: fleet, nodes, queue) of the `inference` client.
#
# Two modes:
#  - host (default): --batch against a fake orchestrate (plain file /
#    directory), no Hurd, no TTY needed;
#  - Hurd VM (GNUAI_VM_TEST=1 and /orchestrate mounted): the same
#    commands against the real orchestrator-translator node.

set -u

say() { printf '%s\n' "$*"; }
fail() { say "test_dc_cli: FAIL: $*"; FAIL=1; }
FAIL=0

BIN="${1:-../src/inference}"
[ -x "$BIN" ] || { say "test_dc_cli: SKIP: $BIN not built"; exit 77; }

VM=0
if [ "${GNUAI_VM_TEST:-0}" = "1" ] && [ -e /orchestrate ]; then
    VM=1
fi

D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT

strip_ansi() { sed 's/\x1b\[[0-9;]*m//g'; }

# --- 1. /conversation submits a conversation command -------------------
if [ "$VM" = 1 ]; then
    ORCH=/orchestrate
else
    # plain file as the fake mount root (like a Hurd translator node):
    # pre-seeded with a status answer, commands are appended to it
    ORCH="$D/orch"
    printf '{"run_id": 7, "state": "idle", "nodes": 4, "online": 32, "queue_len": 0, "instances": []}' \
        > "$ORCH"
fi
OUT=$(printf '/conversation 2\n/quit\n' \
      | INFERENCE_ORCH="$ORCH" "$BIN" --batch - 2>/dev/null | strip_ansi)
printf '%s' "$OUT" | grep -q 'conversation' \
    || fail "/conversation must answer: $OUT"
if [ "$VM" = 1 ]; then
    printf '%s' "$OUT" | grep -q '"run_id":' \
        || fail "real /conversation must return a run_id: $OUT"
    printf '%s' "$OUT" | grep -q 'conversation://run-' \
        || fail "real /conversation must report the /db archive: $OUT"
else
    # the fake mount echoes the submitted line: it must be the command
    grep -q '"command": "conversation"' "$ORCH" \
        || fail "the submitted line must be a conversation command: $(cat "$ORCH")"
    grep -q '"rounds": 2' "$ORCH" \
        || fail "the rounds argument must be forwarded: $(cat "$ORCH")"
fi

# --- 2. /conversation without an orchestrator fails gracefully ----------
# (a missing PARENT directory: open(O_CREAT) then fails with ENOENT,
#  like a non-mounted translator on Hurd)
OUT=$(printf '/conversation\n/quit\n' \
      | INFERENCE_ORCH="$D/no/such/dir" "$BIN" --batch - 2>/dev/null | strip_ansi)
printf '%s' "$OUT" | grep -q 'injoignable' \
    || fail "/conversation without /orchestrate must say so: $OUT"

# --- 3. /conversation rejects a bad rounds argument ---------------------
OUT=$(printf '/conversation 999\n/quit\n' \
      | INFERENCE_ORCH="$ORCH" "$BIN" --batch - 2>/dev/null | strip_ansi)
printf '%s' "$OUT" | grep -q 'usage: /conversation' \
    || fail "/conversation 999 must print the usage: $OUT"

# --- 4. /stats shows the data-center block ------------------------------
if [ "$VM" = 1 ]; then
    OUT=$(printf '/stats\n/quit\n' \
          | INFERENCE_ORCH=/orchestrate "$BIN" --batch - 2>/dev/null | strip_ansi)
    printf '%s' "$OUT" | grep -q '^DC   :' \
        || fail "/stats must show the DC block on the VM: $OUT"
    printf '%s' "$OUT" | grep -q 'online=' \
        || fail "the DC block must report the online fleet: $OUT"
    printf '%s' "$OUT" | grep -q 'file=' \
        || fail "the DC block must report the queue length: $OUT"
else
    OUT=$(printf '/stats\n/quit\n' \
          | INFERENCE_ORCH="$ORCH" "$BIN" --batch - 2>/dev/null | strip_ansi)
    printf '%s' "$OUT" | grep -q '^DC   : run #7, état=idle, nœuds=4, flotte online=32, file=0' \
        || fail "/stats must show the DC block from the status node: $OUT"
fi

# --- 5. Phase 5.2 (VM only): /good twice on the same /reply = 1 row ----
if [ "$VM" = 1 ] && [ -e /db ]; then
    FP="test feedback $$"             # unique prompt: /db is persistent
    OUT=$(printf '/reply %s\n/good\n/good\n/quit\n' "$FP" \
          | INFERENCE_ORCH=/orchestrate INFERENCE_DB=/db "$BIN" --batch - \
          2>/dev/null | strip_ansi)
    N_ANS=$(printf '%s' "$OUT" | grep -c -e 'enregistré dans /db' -e 'doublon')
    [ "$N_ANS" = 2 ] || fail "both /good must answer (got $N_ANS): $OUT"
    # the source of truth is /db: rows render without space after ':'
    printf '%s\n' '{"select": "feedback", "limit": 4096}' >> /db
    N=$(cat /db | grep -o "\"prompt\":\"$FP\"" | wc -l)
    [ "$N" = 1 ] || fail "doublons = 0 au second passage: /db feedback holds $N rows, want 1"
fi

if [ "$FAIL" = 0 ]; then
    say "test_dc_cli: OK"
    exit 0
fi
exit 1
