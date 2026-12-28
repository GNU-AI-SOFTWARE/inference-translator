<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Inference Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# SPEC — Phase 0 frozen contracts

This document **freezes** the contracts of `inference-translator`.
The names, schemas and formats below are **not renameable**:
`orchestrator-translator` (section 3.3 of its `PLAN.md`) and
`data-base-translator` (SSH key registry) depend on them. Any
evolution goes through a `version` bump (section 7), never through a
silent change.

References: `PLAN.md` sections 3.3–3.6 (framing), issues #1–#6
(phase 0 cards of the `KANBAN.md`).

---

## 1. The JSON request trio

Three types of JSON requests, **identical locally** (files read and
written) **and remotely** (frames of the SSH protocol, section 7).
Nothing else travels between the user and the system.

### Type 1 — `request`

The prompt translated into a structured request. Locally: `write`
on `/inference/prompt`, `read` of `/inference/request`. Remotely:
`request` frame sent after `hello`.

Schema (the key order is the one produced by
`inf_request_to_json ()`, byte for byte):

```json
{"prompt":"summarize https://example.org/article in 5 points","task":"summarize","urls":["https://example.org/article"],"params":{}}
```

| Key | Type | Description |
|---|---|---|
| `prompt` | string | raw prompt, as submitted (standard JSON escaping, UTF-8 preserved) |
| `task` | string | see section 3 — `summarize` \| `translate` \| `answer` \| `classify` \| `custom` |
| `urls` | array of strings | extracted URLs, in order of appearance, trailing punctuation trimmed |
| `params` | object | additional parameters; **empty** in phase 0 (`{}`) |

### Type 2 — `status`

Tracking of the orchestrated execution. Locally: `read` of
`/orchestrate/status` (and `/inference/status` for the state of the
interface itself).

```json
{"run_id":42,"state":"running","instances":[{"id":1,"topology":"10,20,5","state":"busy"}]}
```

Interface `state` (`/inference/status`): `idle` \| `composing`
\| `parsed` \| `submitted`.

### Type 3 — `result`

Final aggregated response, the only "official" output of the system.
Locally: `read` of `/orchestrate/result`.

```json
{"run_id":42,"aggregate_strategy":"majority","output":"1. … 2. …","confidence":0.87}
```

---

## 2. POSIX tree of the `/inference` translator

```
/inference
├── prompt      (write)  raw prompt submitted by the user
│               (read)   current last prompt
├── request     (read)   structured request (type 1, JSON)
├── urls        (read)   extracted URLs, one per line, in order
├── task        (r/w)    summarize | translate | answer | classify | custom
├── params      (r/w)    additional parameters (JSON, optional)
├── status      (read)   idle | composing | parsed | submitted
└── version     (read)   version and supported contracts
```

The interface **never** writes into `/orchestrate`: it only reads
`status` (type 2) and `result` (type 3).

## 3. Structured extraction (phase 0: pure core, tested)

- **URL**: frozen POSIX regular expression (ERE):

  ```c
  #define INF_URL_REGEX "https?://[^[:space:]\"'<>]+"
  ```

  Trailing punctuation (`,.;:!?`) is trimmed after extraction. At
  most `INF_URL_MAX` URLs per prompt.
- **Task**: keyword heuristic, frozen table `inf_task_rules[]` (the
  accents use the alternation `r(é|e)sum(é|e)` because a POSIX `[...]`
  class works byte-wise and would not match `é` in UTF-8):

  | Task | Patterns (excerpts) |
  |---|---|
  | `summarize` | `r(é|e)sum(é|e)`, `summar(y|ize)`, `summary` |
  | `translate` | `tradui(s|t)`, `translat` |
  | `answer` | `r(é|e)pond(s|re)`, `answer` |
  | `classify` | `class(e|ify)`, `cat(é|e)gor` |

  No match: `task` is `custom` and the orchestrator applies its
  default policy. Manual override via `write` on `/inference/task`
  (phase 1).
- **Parameters**: `params` stays `{}` in phase 0.

## 4. Mount points

| Mount point | Role |
|---|---|
| `/inference` | interface translator (section 2) |
| `/orchestrate` | orchestrator: `status` (type 2), `result` (type 3), read in streaming |
| `/db` | PostgreSQL registry served by `data-base-translator` (section 7) |

The interface knows only these mount points and the section 1 schemas
— never the other translators' binaries (each stays replaceable).

## 5. Editor protocol

Frozen resolution order: `$VISUAL` → `$EDITOR` → `nano` → `vi`.

- The editor is launched by `fork` + `exec` on a **temporary file**
  under `/tmp`.
- **Zero exit code**: the buffer is read back and re-submitted
  (read-back before submission).
- Non-zero exit code: the buffer is discarded, the interface stays on
  the previous prompt.
- No editor needs a dedicated protocol; graphical editors are
  neither required nor excluded.

## 6. Palette and display conventions

- ANSI escape codes (256 colors) written directly to the terminal,
  `termios` for raw mode — **no TUI library required**: the base
  binary builds with the GNU/Hurd toolchain alone (`PLAN.md` §4).
- Base themes: banner, titles, text, URL, commands, errors, states.
  The `--cli` prototype (section 8) goes through ncurses **if**
  `configure` finds it (`HAVE_NCURSES`); otherwise it is simply
  absent and the core stays buildable.
- **`NO_COLOR`**: if the variable is set and non-empty, no ANSI code
  is emitted.
- **Non-TTY output** (pipe, file): no ANSI code may leak; the
  interactive mode refuses to start without a terminal with an
  explicit message.

## 7. Remote mode: SSH, frames, keys

- **Session**: `inference --remote user@host` runs
  `ssh user@host inference-server`. The server process, launched per
  session, speaks the frame protocol on the stdio streams of the SSH
  tunnel and only accesses the cluster's `/inference` and
  `/orchestrate` files. **No dedicated listening port**.
- **Frame**: fixed header (type: `hello` | `request` | `status` |
  `result` | `error`, payload length) followed by a JSON payload —
  exactly the objects of section 1.
- **Handshake**: on opening, the client sends
  `hello {"version":1}`; the server replies `accept` (with its
  `version`) or `error`. No secret travels in the protocol: the
  identity is that of the SSH key authenticated by sshd.
- **Version**: the contract `version` is negotiated in the `hello`; a
  major version mismatch produces `error`, not silent behavior.
- **Named SSH keys** (ed25519 recommended):
  - the **private** part never leaves the user's workstation;
  - the **public** part is registered by the operator in the
    `users` / `access_keys` registry served by `data-base-translator`
    (`/db`);
  - the server generates `authorized_keys` **from this registry** — the
    single source of truth for remote access;
  - **server-side revocation**: revoking a key in the registry then
    regenerating `authorized_keys` cuts off the user without touching
    others, without redeployment;
  - each SSH authentication failure is logged server-side
    (`auth_failures`: fingerprint, origin, timestamp) via `/db`.
- Encryption, authentication and attempt logging are delegated to
  OpenSSH: **zero encryption library** linked to the project.

## 8. The `--cli` CLI prototype (phase 0)

The binary accepts `--cli` (interface prototype, compiled only if
`HAVE_NCURSES`):

- **Banner** at the top (name, version).
- **Main window**: "Actions" list (frozen slash commands:
  `/editor`, `/task`, `/submit`, `/status`, `/quit`), "Expressions"
  list (including the frozen URL regex), action narration, last JSON
  request displayed.
- **Animated hourglass line** during submission; `q` or `Esc`
  interrupts.
- **Prompt window** `>` at the bottom; UTF-8 input (`setlocale`).
- Without a TTY, `--cli` fails with an explicit message (tested by
  `tests/test_cli.sh`).

### The hourglass (pure data, tested)

7×7 card, 10 frames. Alphabet: `#` glass, `s` sand, `|` thread
(middle column), `.` empty. Sand only flows downward: the first frame
has the top full, the last has the bottom full. Frozen table:
`inf_spinner[10][7][8]` in `src/spinner.c`.

## 9. Build and verify

```sh
# Pure core + contract tests (no dependency, no TTY):
gcc -std=c23 -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
    -Iinclude -o /tmp/test_contract \
    tests/test_contract.c src/contract.c src/expr.c src/actions.c src/spinner.c
/tmp/test_contract                 # 36/36 OK

# Full build (autotools; ncurses optional):
./autogen.sh && ./configure && make && make check
sh tests/test_cli.sh src/inference-translator
./src/inference-translator --version
./src/inference-translator --cli   # ncurses prototype, TTY required
```

## 10. Code conventions

- C23 (`-std=c23`), POSIX.1-2008, GNU style (space before
  parentheses), `-Wall -Wextra`.
- SPDX header `GPL-3.0-or-later` +
  `SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>`
  on each file.
- Comments **in English** in the code, documentation **in French**.
- Home-made test harness (`check` macros and counters), zero external
  framework — same convention as `neuron-translator`.
- Zero allocation in hot paths: caller-provided buffers, fixed-size
  arrays (`INF_URL_MAX`, `INF_URL_LEN`).
- Network/SQL errors ≠ POSIX errors: a non-200 HTTP status is data
  displayed, never an interface error.

## 11. Phase 1 — behavior of the `/inference` translator (MVP)

The translator is mounted by `settrans -a /inference inference-translator`
(on GNU/Hurd, `ON_HURD` build: `main-hurd.c` + `netfs-hooks.c`, pure
engine in `src/fs.c`). The frozen tree (section 2) is static: one
root directory and seven fixed nodes.

### Writes

| Node | Effect |
|---|---|
| `prompt` (w) | stores the raw prompt, parses it into a type 1 `request`, status → `parsed`. The task is re-detected, unless `/inference/task` was manually overridden. |
| `task` (w) | **sticky** task override (`summarize` \| `translate` \| `answer` \| `classify` \| `custom`); the last `request` is updated. Invalid name → refused. Writing `auto` clears the override and re-detects the task from the current prompt. |

### Reads

| Node | Content |
|---|---|
| `prompt` (r) | last raw prompt submitted |
| `request` (r) | exact type 1 JSON of the last request; unreadable (`ENODATA`) before any prompt |
| `urls` (r) | extracted URLs, one per line, in order; same before any prompt |
| `task` (r) | effective task (override or detection) |
| `params` (r) | `{}` in phase 1 |
| `status` (r) | `idle` \| `composing` \| `parsed` \| `submitted` (`parsed` after a `write` on `prompt`) |
| `version` (r) | `{"program":"inference-translator","version":"0.1.0","contract":1}` |

### Errors

Unknown node → refused; read-only node written to → refused;
`request`/`urls` before any prompt → `ENODATA`. No partial state is
ever visible. The server is single-threaded (`netfs_server_loop`):
RPCs are serialized, the engine state needs no lock in phase 1.

### Verification

```sh
# Core + tests, everywhere (no Hurd dependency):
gcc -std=c23 -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
    -Iinclude -o /tmp/test_fs tests/test_fs.c \
    src/contract.c src/expr.c src/actions.c src/spinner.c src/fs.c
/tmp/test_fs                        # 29/29 OK
./autogen.sh && ./configure && make && make check   # + test_posix.sh on mounted Hurd
# On GNU/Hurd, translator actually mounted:
settrans -a /inference inference-translator
echo "résume https://example.org/article" | tee /inference/prompt
cat /inference/request              # exact type 1 JSON
cat /inference/status               # parsed
```

## 12. Phase 2 — the `inference` client (minimal UI)

New `inference` binary (portable build, no TUI library: raw
termios + ANSI codes). It only talks to the mount point, via POSIX
`open`/`read`/`write`: `/inference` by default, overridable with
`--mount DIR` or `$INFERENCE_MOUNT` (used by the tests with a fake
tree).

- **Colored banner** (name, version, contract), `NO_COLOR` respected
  (section 6); without a TTY on both stdin **and** stdout, the
  interactive mode refuses to start with an explicit message (exit 2).
- **Multi-line input** in raw `termios` mode: each non-command line
  is appended to the prompt buffer; `Enter` ends a line, `Backspace`
  erases, `Ctrl-C`/`Ctrl-D` (empty line) quit.
- **Slash commands** (frozen table `inf_actions[]`):
  - `/editor`: writes the buffer to a temporary file
    `/tmp/inf-editor-XXXXXX`, launches the editor (`$VISUAL` →
    `$EDITOR` → `nano` → `vi`, section 5) via `fork`+`exec`; zero exit
    code → the file is read back into the buffer (read-back before
    re-submission); non-zero code → buffer unchanged;
  - `/task TASK`: validates the name (`summarize|translate|answer|classify|custom`)
    then writes `<mount>/task`;
  - `/submit`: writes the buffer into `<mount>/prompt`, then reads
    `<mount>/request` (type 1 JSON displayed) and `<mount>/status`;
  - `/status`: reads `<mount>/status`;
  - `/quit`: quits (exit 0);
  - `/reply [question]`: answers from the training data of the local
    NDJSON cache (`$INFERENCE_TRAINING` or `$HOME/.inference-training.ndjson`,
    filled by `/learn`, `/learn-code`, `/entrainement`) — keyword
    search (`inf_training_search`);
  - `/sigmoid`: visualizes the state of the mounted `/llm1..N` neurons —
    current outputs of the neuron-translator passed through the sigmoid,
    one ASCII bar per output neuron (`inf_parse_neuron_output`,
    `inf_sigmoid_render`);
  - `/entrainement URL|hf://… [dir]`: with an http(s) page, downloads it,
    splits it into excerpts, passes each excerpt through the
    neuron-translator (`input` on `/llm1..N`, output read) and records
    {input, output} in `/db` (`training_data`) and the local cache; with
    an `hf://` URL (`inf_hf_url`), first downloads all the files of the
    HF repo into `[dir]` (default `./data`, like
    `hf sync ./data hf://…`) then applies the same neuron pass;
  - `/hf list|sync hf://[buckets|datasets|models]/<owner>/<repo>[/prefix] [dir]`:
    lists the tree of a Hugging Face repo via the HTTP API
    (`inf_hf_api_url`) or syncs it to a local folder
    (`/hf sync hf://buckets/... ./local`: download via the `resolve`
    endpoint `inf_hf_resolve_url`, local copy, then conversion of each
    file into `/db` `training_data` records — splitting, SHA-256,
    `inf_training_record` — and local cache); buckets (`hf://buckets/…`)
    are revision-less: the tree is listed via
    `…/api/buckets/<o>/<r>/tree?recursive=true` (without `/main`, which
    answers `[]`) and download via `…/buckets/<o>/<r>/resolve/<path>`
    (without `/main`, which 404s); the `prefix` being ignored
    server-side for buckets, the sub-path filtering is applied
    client-side (`inf_hf_path_match`); the tree API paginates at 1000
    entries per page, so `/hf list`, `/hf sync` and
    `/entrainement hf://…` follow the `Link: rel="next"` cursor
    (`inf_hf_link_next`) and merge the pages into a single array
    (`inf_hf_array_merge`);
  - `/db status|search WORD|list [N]|count`: database exploration —
    `status` writes `{"status": true}` on `/db` and displays the answer;
    `search`/`list`/`count` walk the local cache (NDJSON mirror of
    `training_data`, `inf_training_search_list`).
  - `/code [language] description`: first non-trivial fenced code block
    (```) among the top 20 search results (`inf_training_search_list`,
    sorted by IDF score) — first on the chunk's raw text, then after
    decoding (`decode_training_text`); syntax highlighting + source URL
    displayed; fallback: decoded text of the best result, capped at
    2000 characters;
  - **Python data from Hugging Face**: `/hf sync
    hf://datasets/<owner>/<repo>[/prefix] <local-dir>` downloads
    (endpoint `resolve`) then converts each file into `/db`
    `training_data` records. Recommended datasets for the VM (not gated,
    reasonable size):
    - `hf://datasets/ise-uiuc/Magicoder-OSS-Instruct-75K`
      (`data-oss_instruct-decontaminated.jsonl`, ~203 MB, Python-rich
      problems/solutions);
    - `hf://buckets/clairemariecoralie/DeepSeek-V4.1-Flash-Nemotron-Competitive-Coding-Distill-bucket`
      (`data/train.jsonl`);
    - avoid `bigcode/the-stack-smol` (gated) and the `cyber-security`
      bucket (~95 GB). Then: `/db search python`, `/code python …` (rare
      words weigh more thanks to the IDF score).
    Note: large LFS files redirect to the CDN
    (`cdn-lfs.hf.co`, `cas-bridge.xethub.hf.co`, `transfer.xethub.hf.co`) —
    pin these hosts in `/etc/hosts` if the slirp DNS is broken.
    Limit: httpfs serves the body in 64 KB windows
    (`HTTPFS_BLOCK_SIZE`, httpfs-translator) — a large file is only
    ingested over its first window (~64 KB). Prefer therefore **many
    small files** (< 64 KB), or download the complete file from the
    VM (command-line HTTP downloader), split it (`split -b 60000`) and
    serve it locally (`python3 -m http.server 8000 --bind 127.0.0.1`)
    to ingest it via `/entrainement` piece by piece.
    The client accepts `--batch [FILE|-]`: without a TTY, it reads
    commands line by line (file, or stdin with `-`) and executes them —
    to ingest in bulk: `for f in /root/www/py/py-*; do echo "/entrainement
    http://127.0.0.1:8000/py/$(basename $f)"; done > /tmp/cmds.txt` then
    `./src/inference --mount /inference --batch /tmp/cmds.txt`.
- **Automatic DNS**: on each added URL (`/fetch`, `/learn`,
  `/read-code`, `/learn-code`, `/entrainement`), if the host is not a
  literal IP and absent from `/etc/hosts`, it is resolved
  (`getent hosts`) then added to `/etc/hosts` — httpfs thus reaches the
  target without working DNS in the VM (`inf_url_host`,
  `inf_hosts_has`).
- **Info line**: at each prompt, a dimmed line
  (`inf_client_stats_line`: CPU %, memory) is displayed between the
  prompt line and the rest of the window.
- **Narration**: each step displays a `→ <verb> <mount>/<node>` line
  naming the POSIX node concerned (ex. `→ write /inference/prompt`).

### Verification

```sh
gcc -std=c23 -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
    -Iinclude -o /tmp/test_client tests/test_client.c \
    src/contract.c src/expr.c src/actions.c src/spinner.c src/fs.c src/client-core.c \
    src/training.c src/text.c src/stats.c src/jsonlite.c src/history.c src/neuron.c -lm
/tmp/test_client                    # pure client core (112/112)
./autogen.sh && ./configure && make && make check   # + test_client.sh (pty via script(1))
sh tests/test_client.sh src/inference
# On GNU/Hurd with the translator mounted, interactively (serial console):
inference            # then /editor, /submit, /status, /quit
```
