# Resilience report — chaos review of the `inference` client

- **Date**: 2026-12-22 (UTC)
- **Author**: chaos engineer (review requested on the source code)
- **Scope**: `inference-translator/src/{cmds.c,training.c,client.c,history.c}` (+ `nodeio.c`, `client-core.c`, `fs.c`, `netfs-hooks.c`, `rootmode.c`, `include/inference.h`), `orchestrator-translator/src/` (`/llm*` and `/db` paths), `data-base-translator/src/` (trivfs + libpq), `inference-translator/hurd-vm/launch_inference_host.sh`.
- **Campaign run**: `inference-translator/tests/chaos_client.sh` — measured summary: **PASS=4, HANG=4, CRASH=0, INFO=5** (timeout 15 s/case).
- **Blast radius**: campaign 100% on a fake tree `mktemp -d /tmp/gnuai-chaos.*`; no real mount touched; kill-switch = `trap cleanup EXIT INT TERM` + `timeout` on each invocation.

---

## 1. Map of the client's I/O paths

The client never speaks RPC directly: everything goes through POSIX
`open/read/write` on nodes:

| Path | Role | Code |
|---|---|---|
| `/inference/{status,prompt,request,...}` | prompt submission, state polling | `nodeio.c: write_node/read_node`, `cmds.c: cmd_submit` (l.1238) |
| `/db` (root) | line JSON protocol: O_APPEND write + slot read | `nodeio.c: write_root_line/read_root`, `cmds.c: db_store_and_report` (l.939), `db_load_records` (l.3820) |
| `/db/training_data` | phase 2 read | `cmds.c: db_load_records` |
| `/orchestrate` | JSON commands + status/result slots | `nodeio.c: orch_command/orch_read`, `cmds.c: cmd_watch` (l.56), `cmd_conversation` (l.981) |
| `/llm1..16` (**absolute** paths) | probing + neuron inference | `cmds.c: collect_neurons` (l.2329), `cmd_reply` (l.1800), `train_text` (l.2391) |
| `$INFERENCE_TRAINING` (local NDJSON) | fallback cache | `cmds.c: load_training_cache` (l.3797), `db_source` (l.3884) |
| psql (popen) | **last resort** if `/db` serves nothing | `cmds.c: db_load_records` (l.3848-3876) |

**Key constant**: `INF_PROMPT_MAX = 8192` (`inference.h:74`), `INF_JSON_MAX = 12*8192+64`.

---

## 2. Answers to the three scenarios

### 2.1 "If `/db` goes down"

Four sub-cases, **different** behaviors:

| Sub-case | Mechanism | Observed behavior | Verdict |
|---|---|---|---|
| **PG dead, translator alive** | `storage_pg.c: ensure_connected()` (l.339) reconnects lazily; `ops.c` returns EIO on insert, the `status` slot stays readable (`"connected": false`) | test C12: `{"connected": false, ...}` immediately; insert → clean EIO, the translator **does not die** | ✅ PASS |
| **Cleanly unmounted** (`settrans -g /db`) | `open` → ENOENT, `write_root_line` fails | `"/db unreachable (No such file...)"` + for `/db count` fallback to the local cache | ✅ PASS |
| **Node present but translator killed/frozen** (kill -9 of the translator mounted on Hurd, or FIFO on the host side) | `write_root`/`read_node_m` (`nodeio.c:57,91`): `open`/`read`/`write` **blocking, with no timeout at all** | tests C2/C3: **HANG**, killed by `timeout` (rc 124) | ❌ HANG |
| **Node = regular file** (dead pump on the host side `launch_inference_host.sh`, or `touch /db`) | `write_root` uses `O_CREAT` → recreates the node; `read_root` reads back **the request just written** | tests C1a/C4: **false positive**, the client displays `db: {"status": true}` (its own command) as the answer | ⚠️ INFO |

**Major finding — psql fallback with no timeout and no limit** (C1b, ❌ HANG): if `/db` serves no read, `db_load_records` (`cmds.c:3848`) ends with `popen("sudo -u postgres psql -d gnuai -tA -c 'select row_to_json(t) from training_data t order by id'")` — **without LIMIT, without timeout**. Measured on this machine: **35.8 s** for 1,364,315 rows, 128 MB BSS buffer (`cmds.c:1807`). The client looks frozen then crawls (BM25 search over 128 MB on `/reply`).

**Orchestrator side**: the fallback spool (`orchestrate.c:3551-3610`, `spool_pending_line`/`replay_pending_spool`) covers writes that **fail fast** (EIO) — ✅ good. But `db_roundtrip` (`storage_db.c:152`) is a write+read **blocking without timeout**: a frozen `/db` (not absent) blocks the worker indefinitely and the spool never triggers (the write has not returned). The orchestrator's `/llm*` reads, on the other hand, have a real timeout (`instio.c: ORC_INST_READ_TIMEOUT_MS = 30000` ms, O_NONBLOCK poll + 1× retry + incident logged in `scheduler.c:121-155`) ✅.

### 2.2 "If `/llm1` does not answer"

| Sub-case | Behavior | Verdict |
|---|---|---|
| `/llm1` **absent** (ENOENT) | `collect_neurons` (l.2337) skips the probe; `cmd_reply` cache fallback "answer (anchored on …)" | ✅ PASS (test C5) |
| `/llm1` **mounted but mute/corrupted** | probe `read_root("/llm1")` (l.2342, 2554) or post-write `read_root` in `cmd_reply` (l.1864): blocking `read()` without timeout → **client frozen** (same mechanism as C3, absolute `/llm1` paths not relocatable via `--mount`) | ❌ HANG |
| `/llm1` answers **garbage** | `nv == 0` → "neuron unavailable — falling back to cache" (l.1917) | ✅ graceful |
| No neuron, not root | `ensure_ephemeral_neuron` (l.2545) tries `system("settrans …")` → fails → `nllm==0` → clean give-up | ✅ graceful |

Note: the orchestrator itself does not block on a frozen `/llm` (30 s poll, `instio.c:322-380`) and logs the incident — **the client is the only blocking point** on the LLM fleet.

### 2.3 "If the prompt is 1 MB"

- **Client (batch)**: `fgets(line, 8192)` splits the 1 MB line into ~123 chunks; `handle_line` (`client.c:362`) refuses any chunk with `g_blen+llen+1 >= 8192` → only the **last chunk < 8191 B is kept** (test C6: 1 MB → **699 bytes submitted**), **silent** truncation. Test C7: 2×5000 B → 5001 submitted, 2nd line ignored without a message.
- **Client (interactive)**: `read_line` caps at 8191 B/line, `g_buf` at 8192 B — same, silent.
- **`/inference` server**: `fs.c:112-115` truncates at `INF_PROMPT_MAX-1` = **8191 B** (test C10: 1 MB → `request.prompt` = 8191 B, no crash) ✅ bounded.
- **`/db`**: line > `DBT_MAX_LINE` (256 KB, `contract.h:28`) → answer `{"invalid":"toolong"}` and clean rejection (`trivfs-hooks.c:318-336`) ✅. **But** client side, a `/learn` record of a page > ~50 KB produces an escaped JSON exceeding `rec[300000]` (`cmds.c:676`) → `snprintf` truncates → invalid JSON sent → `invalid` answer: **data silently lost** (no crash).
- **History**: `inf_history_load` (`history.c:99`) dynamic realloc → 1 MB line OK in memory; but `inf_history_append` (l.155) re-reads the last line with `fgets(INF_HIST_LINE_MAX+1 = 4097)` → beyond that, comparison on a fragment → **duplicates** possible; and reading the whole file at each append is O(n²) over the session.

---

## 3. Classified findings

| # | Severity | Finding | Evidence | Code ref. |
|---|---|---|---|---|
| F1 | 🔴 **high** | No timeout on `read_node_m`/`write_root`/`orch_read`: node present but frozen = client blocked **indefinitely** | C2, C3, C9 (rc 124) | `nodeio.c:57,91,196,258` |
| F2 | 🔴 **high** | `popen(psql … select row_to_json …)` fallback without LIMIT/timeout: ~36 s measured on 1.36 M rows, 128 MB in BSS | C1b | `cmds.c:3848-3876`, `cmds.c:1807` |
| F3 | 🟠 medium | `O_CREAT` on mount roots (`write_root`, `write_node_m`, `orch_read` fallback) recreates an absent node → **false positives** (answer = echo of the request) | C1a, C4, C8 | `nodeio.c:64,157,186` |
| F4 | 🟠 medium | No **stale** answer detection: `db_store_and_report` reads the slot right after the write, may display the previous answer (only `orch_command` compares against the baseline, `nodeio.c:246-285`) | code review | `cmds.c:939-975` |
| F5 | 🟠 medium | Silent prompt truncation at 8191 B (batch: fgets chunks ignored) | C6, C7, C10 | `client.c:362`, `fs.c:112` |
| F6 | 🟡 low | `/learn` records > ~50 KB → JSON truncated in `rec[300000]` → `invalid` on the `/db` side, silent loss | code review | `cmds.c:676`, `cmds.c:2035` |
| F7 | 🟡 low | Orchestrator: `db_roundtrip` without timeout — a frozen `/db` blocks the worker; the spool only covers fast failures | code review | `storage_db.c:152-243`, `orchestrate.c:3666` |
| F8 | 🟡 low | `inf_history_append`: dedup on a fragment if line > 4096 B, and O(n) re-read of the file at each append | code review | `history.c:155-190` |
| F9 | 🟢 OK | `/db` translator: PG dead → `connected:false` readable, clean EIO, lazy reconnect, never crashes | C12 | `storage_pg.c:339`, `ops.c`, `trivfs-hooks.c:303-310` |
| F10 | 🟢 OK | Orchestrator: `/llm*` probes with 30 s poll + retry + incident; idle autoscaler | code review | `instio.c:30-35`, `scheduler.c:121` |
| F11 | 🟢 OK | `launch_inference_host.sh`: `flock -n` lock per uid, throwaway PG cluster on a free port, `pg_ctl stop -m immediate` at cleanup | code review | `hurd-vm/launch_inference_host.sh:63-115` |
| F12 | 🟡 low | No signal handler in `--batch` mode (handler set only in interactive mode); `on_signal` does `_exit(0)` (masks SIGTERM) | C11 | `client.c:96-101, 471-475` |

---

## 4. Reproducible chaos test plan for the client

Delivered implementation: **`inference-translator/tests/chaos_client.sh`** (13 cases, `CHAOS_ONLY=` to filter, `CHAOS_TIMEOUT=` for the timeout, verdicts PASS/HANG/CRASH/INFO). Hypotheses, injections, metrics:

| Case | Hypothesis | Injection | Metric / criterion |
|---|---|---|---|
| C1a/C4 | "/db absent or dead pump → clear message" | `rm $T/db`; regular file | expected: `unreachable` + rc 0; **observed: echo false positive** (F3) |
| C1b | "bounded psql fallback" | `/reply` with `/db` absent | MTTR; **observed ~36 s / 1.36 M rows, no timeout** (F2) |
| C2 | "write to a frozen node does not block" | FIFO without reader on `$T/db` | timeout 15 s; **observed HANG** (F1) |
| C3 | "read from a mute node does not block" | FIFO held open (`exec 8<>`) | **observed HANG** (F1) |
| C5 | "/llm1..16 absent → cache fallback" | no `/llm*`, `/db/training_data` served | ✅ PASS, cache-anchored answer |
| C6/C7 | "1 MB prompt rejected cleanly" | 1 MB line in batch; 2×5000 B | **observed: 699 B / 5001 B, silent truncation** (F5) |
| C8/C9 | "/orchestrate absent/mute" | `rm $T/orch`; FIFO on `$T/orch` | C8: echo false positive (F3); C9: **HANG** (F1) |
| C10 | "1 MB prompt server-side truncated without crash" | write 1 MB on the `prompt` node of the `--root` engine | ✅ 8191 B, no crash |
| C11 | "SIGTERM in batch" | kill -TERM mid-batch | rc 0/143, no process leak |
| C12 | "PG dead, translator alive" | `db-translator --conninfo` to a closed port | ✅ `connected:false`, EIO, survives |

**Hurd extensions (VM `mistral-vm-debian-hurd`) to replay for real**: `settrans -g /db` (clean unmount); `kill -9 $(pidof db-translator)` with the node still mounted (frozen RPC → reproduces F1 on Hurd); `kill -STOP` on postgres (translator blocks in `PQexec` → io_write never answered); `tc qdisc add dev eth0 root netem delay 5000ms` + `loss 30%` during `/entrainement hf://…`; kill of an `llm$i` pump of `launch_inference_host.sh` (32 `sleep 0.05` loops, stale canned answer → F4).

**Documented emergency stop**: `trap cleanup EXIT INT TERM` + `timeout $TMO` per invocation + `pkill -f gnuai-chaos`; no case touches anything outside `$WORK`.

---

## 5. Recommended fixes (by priority)

1. **Timeouts everywhere client-side** (F1): reuse the `instio.c` pattern (open `O_NONBLOCK` + `poll()` 100 ms, global budget e.g. 5 s, `errno=ETIMEDOUT`) in `read_node_m`, `write_node_m`, `write_root`, `orch_read`/`orch_command` (the bounded poll exists but each internal `read_node_m` can block). A global `alarm()` per slash command is a cheap alternative.
2. **Never `O_CREAT` on a mount root** (F3): open service nodes without `O_CREAT` (or `lstat` + exclude S_ISREG); an absent node must produce ENOENT, not an echo file.
3. **Staleness detection** (F4): sequence number/clock in the line protocol (`{"seq":N,…}` echoed back by the slot) — `db_store_and_report`/`db_status` wait for `seq > seq_sent` with timeout, like `orch_command`.
4. **Bound the psql fallback** (F2): `LIMIT` + `statement_timeout` (`PGOPTIONS='-c statement_timeout=5000'`) + `timeout` on the `popen`; prefer the local NDJSON cache first if `/db` is known dead (circuit breaker: after N EIO failures, do not try psql for T seconds).
5. **Large prompt** (F5/F6): warn explicitly on truncation (`"prompt truncated to 8191 B"`), cleanly refuse > `INF_PROMPT_MAX` in batch (unsplit line: read until `\n` and reject), and size `rec`/`ein` at `6×INF_PROMPT_MAX` or reject before escaping (F6).
6. **Orchestrator** (F7): poll + `SO_SNDTIMEO`-equivalent on `db_roundtrip` (node fd in O_NONBLOCK + poll 5 s); if the write blocks, spool anyway (timeout = failure).
7. **History** (F8): dedup by hash of the last line read in full (read backwards in blocks), or `fstat` + bounded tail read.

---

## 6. Campaign summary (2026-12-22, this machine)

```
PASS=4  HANG=4  CRASH=0  INFO=5   (timeout 15 s/case)
HANG: C1b (psql without timeout), C2 (wedged write), C3 (wedged read /db), C9 (wedged read /orch)
INFO: C1a/C4/C8 (echo false positives), C6/C7 (silent truncation 1 MB)
```

**Conclusion**: the `inference` client never crashes (0 CRASH), degrades gracefully when dependencies are *absent* or *failing fast* (local cache, "unreachable" messages), but **freezes indefinitely as soon as a node is present and mute** (F1) and **blocks for tens of seconds on the unbounded psql fallback** (F2). Perceived resilience therefore depends crucially on the failure mode of `/db` and `/llm1` — exactly what the C1–C12 campaign documents.
