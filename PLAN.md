<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Inference Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# Inference Translator — Project and roadmap

`inference-translator` is the **human-machine interface layer** of
the GNU AI stack for GNU/Hurd, in the spirit of a command-line
coding agent: it receives the user's prompts, composes with any
text editor (`$EDITOR`: nano, vim, emacs, any command-line editor),
explains what it does at each step, and exposes the result in
**structured** form (request, status, result) to
[orchestrator-translator](https://github.com/gnu-ai/orchestrator-translator).
It performs no neural computation, no application-level network
request, and no persistence itself: it translates the user's intent
into a POSIX request — or into JSON frames travelling over an
**encrypted SSH session** when GNU AI runs in a **datacenter or a
local cluster**, accessible with a **per-user named SSH key**.

License: GPLv3 or later. Language: C23, POSIX.1-2008, Hurd
interfaces (`trivfs` for the MVP, `netfs` once the command tree
grows).

---

## 1. Role and positioning

The Hurd spirit is respected: each responsibility stays in a
dedicated translator; the interface only **translates** the human
into a filesystem and vice versa.

| Component | Responsibility | Link |
|---|---|---|
| `inference-translator` | dialogue interface: prompts, editor, colors, structured requests, remote access | this repo |
| `orchestrator-translator` | coordination: scheduler, supervisor, evaluator, aggregator | gnu-ai/orchestrator-translator |
| `neuron-translator` | compute unit: feedforward sigmoid network | gnu-ai/neuron-translator |
| `httpfs-translator` | pure HTTP → filesystem transport | gnu-ai/httpfs-translator |
| `data-base-translator` | PostgreSQL persistence | gnu-ai/data-base-translator |

### The two faces of the same role

`inference-translator` is a **two-faced translator**:

- **POSIX face** (translator `/inference`): a prompt submitted via
  `write` is stored, analyzed, and exposed as a **structured request**
  readable via `read`. This is the face the orchestrator consumes —
  contract frozen in phase 0, conforming to section 3.3 of
  `orchestrator-translator`'s `PLAN.md`.
- **Interactive face** (client `inference`): a colorful, animated
  command-line UI that explains what it does, lets the user compose
  the prompt in `$EDITOR`, and displays the aggregated result in
  streaming as soon as the orchestrator has produced it.

The two faces share the same state: the `inference` client is
only a front-end that reads and writes in `/inference`. Anything
doable interactively is also doable in pure POSIX
(`echo "summarize https://…" | tee /inference/prompt`).

### The two deployment modes

The same contract works in two situations, without the client
seeing any difference:

- **Local mode**: everything runs on the machine; the translator is
  mounted by `settrans` on `/inference`, the orchestrator on
  `/orchestrate`, everything goes through the filesystem.
- **Remote mode**: the GNU AI stack (inference, orchestrator,
  neurons, PostgreSQL) runs in a **datacenter or a local cluster**;
  the user only has the UI locally, which opens an **SSH session** to
  the cluster (authentication by named SSH key); the contract's
  JSON frames travel over the SSH channel.

The invariant is the JSON request trio of section 3.3: locally
these are files read in `/inference` and `/orchestrate`, remotely
they are frames carrying exactly the same objects.

---

## 2. Main features

1. **Prompt reception**: interactive multi-line input or POSIX
   `write` on `/inference/prompt`.
2. **Built-in editor**: compose the prompt in any command-line text
   editor via `$VISUAL`/`$EDITOR` (nano, vim, emacs, ed…), launched
   on a temporary file; the buffer is read back and re-submitted when
   the editor exits. A command-line editor is enough: no mandatory
   embedded TUI.
3. **Action narration**: in the manner of modern CLI agents
   (Mistral Vibe), each step is narrated before being executed —
   "I read the prompt", "I extract the URL https://…", "I submit
   the request to the orchestrator", "I wait for the aggregated
   result" — with the POSIX mount point concerned.
4. **Three structured JSON requests** (the core of the contract,
   section 3.3): `request` (prompt → structured request),
   `status` (execution tracking), `result` (final aggregated
   response). Same schemas locally (files) and remotely (frames).
5. **Structured extraction**: URLs (regular expression), task type
   (summarize, translate, answer, classify…), parameters (language,
   length, constraints), exposed in `request`.
6. **Color and animation interface**: ANSI escape code (256
   colors) directly via `termios` — no external TUI dependency.
   Banner, waiting spinner, progress bar, clean prompt redisplay.
7. **Syntax highlighting**: the displayed prompt distinguishes
   text, URLs, commands; `status` and `result` are colored (keys,
   strings, numbers, instance states).
8. **Streaming display**: incremental reading of `status` then of the
   final `result` (typewriter effect); intermediate statuses are
   displayed as data, not as errors.
9. **Remote datacenter/cluster mode**: the client opens an **SSH
   session** to the cluster (`inference --remote user@host`); a
   server process launched by the session relays the
   `request` → `status` → `result` cycle over the encrypted
   channel. Authentication relies on **named SSH keys**,
   registered by the operator and **revocable server-side** without
   redeployment.
10. **Translator interface**: `/inference` stays drivable in pure
    POSIX (`cat`, `tee`, `settrans`), hence scriptable and testable
    without a terminal; local mode needs neither socket nor key.

---

## 3. Architecture and data flow

### 3.1 Overview — local mode

```
   user ◄──────► client `inference` (UI: colors,
        │                $EDITOR editor, animations, narration)
        │ read/write
        ▼
┌───────────────────────┐        read          ┌──────────────┐
│  inference-translator │ ─────────────────────►│ orchestrator │
│       (/inference)    │  structured request  │(/orchestrate)│
└───────────────────────┘                      └──────┬───────┘
        ▲                                              │ read
        │ read: status/result streamed                  ▼
        └────────────────────────────────  /orchestrate/{status,result}
```

### 3.2 Overview — remote mode (datacenter / local cluster)

```
  user machine                 datacenter / local cluster
┌────────────────────┐   SSH     ┌─────────────────────────────┐
│ client `inference` │◄─────────►│ sshd ──► inference-server  │
│ (UI, editor,       │  frames   │ (process launched by the    │
│  colors)           │  JSON     │  session, no dedicated     │
└────────────────────┘           │  listening port)           │
   named SSH key                  │   ▼                         │
   (ed25519, standard agent)      │ /inference, /orchestrate,  │
                                 │ neurons, PostgreSQL         │
                                 └─────────────────────────────┘
```

The orchestrator then continues its nominal flow (httpfs →
N neuron-translator → aggregation → PostgreSQL), described in section
3.2 of its `PLAN.md`. `inference-translator` knows the orchestrator
only through the mount points and the contract schemas — never the
binaries.

### 3.3 The three JSON requests (frozen in phase 0)

The contract rests on **three types of JSON requests**, identical
locally (files read/written) and remotely (frames of the section 3.5
protocol). Nothing else travels between the user and the system.

**Type 1 — `request`**: the prompt translated into a structured
request. Locally: `write` on `/inference/prompt`, `read` of
`/inference/request`. Remotely: `request` frame sent after
`hello`.

```json
{
  "prompt": "summarize https://example.org/article in 5 points",
  "task": "summarize",
  "urls": ["https://example.org/article"],
  "params": { "language": "en", "points": 5 }
}
```

**Type 2 — `status`**: tracking of the orchestrated execution.
Locally: `read` of `/orchestrate/status` (and `/inference/status`
for the state of the interface itself).

```json
{
  "run_id": 42,
  "state": "running",
  "instances": [
    { "id": 1, "topology": "10,20,5",  "state": "busy" },
    { "id": 2, "topology": "10,30,5",  "state": "busy" },
    { "id": 3, "topology": "10,20,10", "state": "failed" }
  ]
}
```

**Type 3 — `result`**: the final aggregated response, the only
"official" output of the system. Locally: `read` of
`/orchestrate/result`.

```json
{
  "run_id": 42,
  "aggregate_strategy": "majority",
  "output": "1. … 2. … 3. …",
  "confidence": 0.87
}
```

The orchestrator reads the URLs from it (which it hands to
`httpfs-translator`), the task and the parameters; it **never**
needs to interpret natural language itself. Task detection is
heuristic and can be overridden explicitly via `/inference/task`; in
case of doubt, `task` is `custom` and the orchestrator applies its
default policy.

### 3.4 POSIX tree of the `/inference` translator

```
/inference
├── prompt      (write)  raw prompt as submitted by the user
│               (read)   current last prompt
├── request     (read)   structured request (type 1, JSON)
├── urls        (read)   extracted URLs, one per line, in order
├── task        (r/w)    task type: summarize | translate |
│                        answer | classify | custom ; writing "auto" clears the override
│                        (re-detection from the current prompt)
├── params      (r/w)    additional parameters (JSON, optional)
├── status      (read)   state: idle | composing | parsed | submitted
└── version     (read)   version and supported contracts
```

### 3.5 Remote mode: SSH, frame protocol and keys

Remote mode delegates transport to **OpenSSH**:

- **Session**: `inference --remote user@host` runs
  `ssh user@host inference-server`. The server process, launched
  per session, speaks the frame protocol on the stdio streams of
  the SSH tunnel and only accesses the cluster's `/inference` and
  `/orchestrate` files.
- **Encryption and authentication: delegated to OpenSSH** — no port
  to watch, no certificate to manage, no encryption library tied to
  the project.
- **Frame**: fixed header (type: `hello` | `request` | `status` |
  `result` | `error`, payload length) followed by a JSON payload —
  exactly the objects of section 3.3 for `request`, `status` and
  `result`.
- **Handshake**: on opening, the client sends
  `hello { "version": 1 }`; the server replies `accept` (with its
  `version`) or `error`. No secret travels in the protocol: the
  user's identity is that of the SSH key authenticated by sshd.

**Named SSH keys**:

- Standard SSH keys (ed25519 recommended), one identity per user;
  the private part never leaves the user's machine.
- **Registered by the operator** of the datacenter/cluster in the
  registry (`users`, `access_keys`) served by
  `data-base-translator`; the `inference` server **generates
  `authorized_keys` from this registry** — the single source of
  truth for remote access.
- **Revocable server-side**: revoking a key in the registry then
  regenerating `authorized_keys` cuts off the user without touching
  others, without redeployment.
- Each SSH authentication failure is logged server-side (submitted
  fingerprint, origin, timestamp) in `auth_failures`, via `/db`.

### 3.6 Interface contracts (key principle)

Locally, each interaction goes through the filesystem, never
through sockets or proprietary APIs; the remote mode's SSH channel
is the only exception, confined to the network hop. The following
contracts are frozen from phase 0, aligned with section 3.3 of the
orchestrator's plan:

| Contract | Exchange |
|---|---|
| `user → inference` | `write` of the prompt on `/inference/prompt` (or input via the interactive client); `read` of `status`, `request`. |
| `orchestrator → inference` | `read` of the structured request `/inference/request` (type 1). |
| `inference → orchestrator` | `read` of `status` (type 2) and `result` (type 3) on `/orchestrate`; the interface never writes to the orchestrator. |
| `client → editor` | `fork`/`exec` of `$VISUAL` (else `$EDITOR`, else nano, else vi) on a temporary file; buffer read-back if exit code is zero. No editor needs a dedicated protocol. |
| `remote client → server` | SSH session (OpenSSH): `hello` then `request`/`status`/`result`/`error` frames on the encrypted channel; identity carried by the named SSH key authenticated by sshd. |

---

## 4. Design decisions

### Why two binaries (translator + client)?

Separating the `/inference` translator (no terminal, no global
state, testable with POSIX alone) from the `inference` client (UI)
prevents a user interface from embedding itself in a mounted
translator, and allows using either without the other. This is the
Hurd convention (in the manner of `settrans` and the translators it
drives): the client only does `open`/`read`/`write` on
`/inference` and `/orchestrate`.

### Why SSH in remote mode, and not httpfs or a dedicated socket?

`httpfs-translator` is a **one-way transport for fetched content**
(reading `content`/`headers`/`status`): no authenticated handshake,
no bidirectional channel, no notification. A dedicated TCP socket
would require us to manage the listening port, certificates and
encryption ourselves. OpenSSH provides everything remote mode
needs — encryption, key-based authentication, access control,
logging — and already runs on every server: the client invokes the
`ssh` binary, the server listens on no port. The contract does not
change: the SSH channel carries the **same JSON trio** as local
mode. The exception to "everything through the filesystem" is
confined to the network hop: on the cluster side, the server process
only talks to the `/inference` and `/orchestrate` files.

### Encryption and authentication: delegated to OpenSSH

The frame protocol (header + JSON) is defined here; everything
else — channel encryption, user authentication, attempt control —
is delegated to OpenSSH. No cryptography is written in this project,
no TLS library is linked: remote mode requires only the `ssh` binary
on the user's workstation and `sshd` on the cluster, system
standards.

### Named, revocable SSH keys

Chosen model: the user's standard SSH keys, like git access — the
operator registers the **public** named key in the registry
(PostgreSQL via `data-base-translator`), the server generates
`authorized_keys` from this registry, and revoking a key cuts off
the user without redeployment. A key does not identify a machine: the
same user can connect from several workstations; revocation cuts
them off from everywhere.

### No TUI library

Colors, cursor, spinner and erasures go through ANSI sequences written
directly to the terminal, with `termios` for raw mode. No dependency
on ncurses or any framework: the MVP must stay buildable with the
GNU/Hurd toolchain alone. Syntax highlighting is a minimal rules
table (URL, JSON, light markdown), not a full engine.

### The editor is a child process, not a dependency

Launching nano, vim, emacs or any other editor is a simple
`fork` + `exec` on a temporary file under `/tmp`, with redisplay of
the edited buffer. No specific integration: the standard environment
variable does the work. Graphical editors are neither required nor
excluded: what matters is the exit code and the file.

### Silent interface vs talking interface

The `/inference` translator tells nothing: it exposes data.
Narration ("I do X") is the responsibility of the interactive client,
which displays each step with the POSIX file concerned. Thus a script
consuming `/inference` never has to filter prose.

### Neutrality toward the orchestrator

`inference-translator` knows only `/orchestrate` and the phase-0
contract schemas. It assumes neither the number of instances, nor the
existence of `httpfs` or PostgreSQL: these details stay in the
orchestrator, per the principle "each translator stays
replaceable".

### The cluster from phase 3: a minimal SSH transport before full remote mode

The `inference` client can drive a **remote** stack from phase 3 —
the JSON trio travels over a minimal SSH channel to the
orchestrator of a Hurd cluster — well before phase 5 (per-session
server, revocable keys). Why this placement: the
`request`/`status`/`result` trio is the invariant **of both modes**,
and the cluster is a property of the stack, not an access
convenience. Routing the trio over SSH from phase 3 proves the
contract on both transports (local files, SSH channel) before the
full remote-mode ergonomics exist. Phase 5 then only adds named
security (registry, revocation) and the per-session server — never a
rework of the contract itself.

---

## 5. Phases

Each phase has a deliverable, acceptance criteria and an explicit
dependency. Phase 3 of `orchestrator-translator` (network
acquisition) depends on our MVP (phases 0–1): these two threads are
priorities.

### Phase 0 — Specification and contracts (before any code)

- Freeze of the **JSON request trio** `request`/`status`/`result`
  (section 3.3) and of the `/inference` tree (section 3.4).
- Freeze of remote mode: SSH transport (server command, arguments,
  session), frame format, `hello` handshake, version handling,
  registry of public SSH keys.
- Editor protocol: resolution order `$VISUAL` → `$EDITOR` →
  `nano` → `vi`, temporary file, exit-code semantics.
- Palette and display conventions (ANSI codes, base themes,
  `NO_COLOR` setting).
- Mount point convention: `/inference`, `/orchestrate`.
- **Deliverable**: `SPEC.md` + compilable code skeleton.
- **Acceptance**: cross-review of the contracts with
  `orchestrator-translator` — the `read` of `/inference/request`
  must be enough for its phase 3 without modifying its code; the
  SSH key registry (`users`/`access_keys`) validated with
  `data-base-translator`.

### Phase 1 — MVP: the `/inference` translator (local mode)

- Translator mounted via `settrans` on `/inference`.
- `write` of the prompt on `/inference/prompt`; URL extraction
  (simple regular expression, no HTML interpretation).
- `read` of `/inference/request` (type 1), `/inference/urls`,
  `/inference/task`, `/inference/status`.
- Minimal heuristic task detection (keywords: "summarize",
  "translate", "answer"…), manual override via `/inference/task`.
- **Deliverable**: `inference-translator` buildable under Hurd, POSIX
  tests (`echo … | tee /inference/prompt && cat /inference/request`).
- **Acceptance**: a prompt containing a URL produces an exact
  `request`; `make check` green.

### Phase 2 — The `inference` client: minimal UI

- Colored banner, multi-line input (raw `termios` mode), base
  commands (`/editor`, `/task`, `/submit`, `/status`, `/quit`).
- `$EDITOR` integration: compose the prompt in nano/vim/emacs,
  buffer read-back, re-submission.
- Narration of actions with the POSIX node concerned at each step.
- **Deliverable**: working `inference` client against the phase 1
  translator.
- **Acceptance**: a user composes a prompt in their editor, submits
  it, and sees the `request` explained then displayed.

### Phase 3 — Rich interface: colors, animations, streaming

- Syntax highlighting of the prompt (URLs, light markdown) and of
  JSON outputs (keys, strings, numbers); instance states and HTTP
  statuses colored as data, not as errors.
- Animations: spinner while waiting for `result`, typewriter effect
  on the output, clean redisplay.
- Incremental reading of `status` (type 2) then `result` (type 3) as
  produced by the aggregator.
- **Cluster mode from this phase**: the `inference` client can drive
  a **remote** stack — the JSON trio travels over a minimal SSH
  channel to the orchestrator of a Hurd cluster (2 to 5 nodes); full
  remote mode (per-session SSH `inference` server, revocable named
  key registry) is fleshed out in phase 5.
- **Deliverable**: full UI against an orchestrator simulated by test
  files, including through the cluster's SSH channel (simulated on a
  local loopback).
- **Acceptance**: visual demo without flicker (atomic redisplay),
  `NO_COLOR` respected and non-TTY redirections respected (no ANSI
  into a pipe).

### Phase 4 — End-to-end integration with the orchestrator

- Full scenario: prompt (editor) → `request` → orchestrator
  (httpfs, N neuron-translator) → aggregated `result` displayed in
  streaming in the UI.
- Display of `status` (started instances, states, scores) as
  progress data.
- **Deliverable**: end-to-end demo on Debian GNU/Hurd.
- **Acceptance**: the same prompt works via the UI and via pure
  `tee`/`cat`; depends on phases 1–3 of `orchestrator-translator`.

### Phase 5 — Remote mode: SSH, datacenter and local cluster

- `inference-server` process launched per SSH session
  (`ssh user@host inference-server`), speaking the frame protocol on
  stdio and connecting the local `/inference` and `/orchestrate`
  to the cluster; no dedicated listening port.
- Registry of named public SSH keys in PostgreSQL via
  `data-base-translator`; registration, `authorized_keys`
  generation from the registry, **server-side revocation**, log of
  refused SSH attempts.
- Client side: `inference --remote user@host` (standard SSH
  authentication: agent or the user's key); without this option,
  local behavior unchanged.
- **Deliverable**: a complete GNU AI stack running on a local
  cluster (several machines or containers), UI on the user's
  workstation.
- **Acceptance**: the same prompt gives the same result in local and
  remote mode, changing nothing on the client except `--remote`;
  revoking a key blocks its user without affecting others; the server
  listens on no port other than sshd.

### Phase 6 — History and session ergonomics

- History of the session's prompts (navigation, re-edition in
  `$EDITOR`, re-submission).
- `history`, `replay` commands client-side, consistent with the
  `replay`/`history` commands of `/orchestrate` (phase 4 of the
  orchestrator) — without duplicating persistence, which stays in
  PostgreSQL via `data-base-translator`; the interface only keeps
  volatile session state.
- **Deliverable**: complete multi-request interactive session.
- **Acceptance**: replaying a previous request from the UI only emits
  a `write` on `/inference/prompt` (or a `request` frame in remote
  mode).

### Phase 7 — Hardening, tests, CI

- Deterministic translator tests (terminal-less POSIX suites),
  client tests via pseudo-terminals.
- Remote mode tests: test sshd on loopback, refused key, hot
  revocation, session cut mid-execution.
- CI under QEMU GNU/Hurd, driven by the
  [gnu-ai/mistral-vm-debian-hurd](https://github.com/gnu-ai/mistral-vm-debian-hurd)
  sandbox.
- User documentation (`docs/interface.md`, `docs/remote.md`) and
  architecture (`docs/architecture.md`).
- **Deliverable**: version 1.0.

### Phase 8 — Production remote session (post-v1.0)

- Reconnection and resume: a network cut during a request does not
  lose the request — the `request` frame is replayed and the session
  resumes where it left off (persistent state stays in PostgreSQL,
  never in the client; no duplicates in the database).
- Several simultaneous users server-side: one `inference-server` per
  SSH session (phase 5), without interference; the key registry
  serves N named users at once.
- Production UI: progress of the current request, cluster and
  instance state displayed from `/orchestrate`, session resume after
  reconnection.
- **Deliverable**: production remote client, version 1.1.
- **Acceptance**: cut + reconnection → same result, request not
  duplicated in the database; 2+ simultaneous users, results
  identical to isolated execution; no port open besides sshd.

### Phase 9 — `>` prompt anchored in `/db`: the LLM answer imposed by training data

- **Versioned contract extension** (the section 3.3 trio stays valid;
  added fields are optional and announced by `/inference/version`):
  - type 1 `request`: `params.grounded` (boolean) and
    `params.context` (array of excerpts
    `{ "source_url": …, "checksum": …, "excerpt": … }`, bounded by
    `params.max_excerpts`); the task becomes `answer`;
  - type 3 `result`: `sources` (array `{ "source_url", "checksum" }`
    cited by the aggregation) and `grounded` (`true` | `false` |
    `"empty"` when no `/db` excerpt matches — never a silent
    hallucination).
- **Client side**: at the `>` prompt, a prompt prefixed by `?` (ex.
  `? what is the backup procedure`) or the `/grounded [question]`
  command triggers anchoring: keyword search in
  `/db/training_data` (paginated POSIX read, checksum dedup),
  writing of `/inference/params` (`grounded` + `context`), then
  classic submission; narration `→ search /db/training_data …` then
  `→ write /inference/params`. Without the prefix, the `>` prompt
  stays free.
- **Pure POSIX equivalent**:
  `echo '{"grounded": true}' | tee /inference/params` then
  `echo "…" | tee /inference/prompt` then `cat /inference/request`.
- **Response produced by the neuron**: the response is not a string
  found in `/db`, it is **computed by `neuron-translator`** on the
  anchoring material — exactly as `/entrainement` already does
  (`collect_neurons` on `/llm1…N`, `inf_text_to_vector`,
  `write input`, reading of the `Output:` section via
  `inf_parse_neuron_output`): the `?` prompt and the retained `/db`
  excerpts are vectorized (same `inf_text_to_vector` as
  `/entrainement`), written into the `input` of each `/llm1…N`, and
  the output read from the neuron constitutes the response; the
  `/entrainement` records (the `output` field of `training_data`)
  serve as reference. The produced {prompt, context, output} pair is
  recorded back into `/db` (`training_data`) — the learning loop
  closes.
- **Orchestrator side** (following phases 3 and 5): `params.context`
  is distributed to the N instances `/llm1…N` — each neuron's input
  is the prompt **plus** the vectorized `/db` excerpts; the
  aggregator (majority vote / average, phase 1) combines the neuron
  outputs and requires `sources` citations when `grounded` is true.
- **Deliverable**: frozen contract (`SPEC.md` update), client,
  translator and orchestrator implemented, POSIX tests (`make check`
  green).
- **Acceptance**: with a known corpus loaded via
  `/learn`/`/entrainement` (hence present in `/db/training_data`), a
  `? …` prompt produces an LLM answer based solely on that data, with
  `sources` citing verifiable `source_url` + checksum
  (`cat /db/training_data/<id>`); without a match, the result carries
  `grounded: "empty"`; demo on Debian GNU/Hurd (QEMU).
- **Depends on**: data-base phase 3 (`training_data` served paginated
  for reading) and orchestrator phases 3–5.

### Phase 10 — `/db` as source of truth for `/reply` and search

- `/reply [question]` queries `/db` directly (keyword search served
  by `data-base-translator`, paginated read of `/db/training_data`)
  instead of only the local NDJSON cache; the response is the
  **neuron output** — the `output` field of `/entrainement` records,
  or re-execution of `/llm1…N` on the matching excerpts
  (`inf_text_to_vector` → `write input` → read `Output:`); this
  cache, filled by `/learn`, `/learn-code`, `/entrainement` and
  `/hf sync`, is now only a **read-only mirror** of
  `training_data`.
- `/db search WORD…` serves the database itself; `/db list [N]` and
  `/db count` read `/db` directly.
- **Deliverable**: realigned client, updated `SPEC.md` and man page.
- **Acceptance**: local cache emptied
  (`rm "$HOME/.inference-training.ndjson"`), `/reply` still answers
  from `/db`; every cited answer is re-readable in pure POSIX via
  `/db/training_data/<id>`.
- **Depends on**: phase 9 + data-base phase 7 (bounded paginated
  reads of `training_data`).

### Phase 11 — Fidelity, grounding metrics and measurement loop

- Metrics persisted via `/db` and exposed in `/db/status`: rate of
  `grounded: true` answers with resolvable `sources` (checksum
  verified by `data-base-translator`), rate of `grounded: "empty"`,
  search latency, number of injected excerpts.
- The orchestrator's evaluator (phase 5, then phase 7) penalizes
  outputs from unanchored instances when `grounded` is true and
  weights the aggregation accordingly.
- **Deliverable**: metrics in `/db/status`, penalty policy in the
  aggregation, documentation.
- **Acceptance**: on a labeled set, the anchored answer beats the
  free answer in measured fidelity (resolvable citations); all
  metrics are readable in pure POSIX (`cat /db/status`).
- **Depends on**: phases 9–10 + orchestrator phase 5.
- The missing training component is delivered:
  `scripts/train-from-db.py` reads `training_data` from `/db` (psql,
  NDJSON cache fallback), splits conversations into
  question→answer pairs, trains the sigmoid MLP (same forward pass
  and same deterministic init as `neuron-translator`) by backprop,
  and emits a loadable `.nn` v2 (`echo 'load /tmp/model.nn' | tee
  /llm1`) — the loop closes: `/db` → `.nn` → `/llm1…N` → `/reply`.

### Phase 12 — LLM-style answers even without a cluster (delivered, offline)

- Off-cluster (no `/llm<N>` mounted), `/reply` no longer dumps the raw
  record truncated to 2000 characters: `inf_training_answer`
  (`src/training.c`) composes a short anchored answer — the best
  sentences (IDF score of the question words) of the matching NDJSON
  records, or a window of about 240 characters around the first
  keyword for transcripts without punctuation — cited with the
  record's `source_url`.
- The neuron path (`/llm1…N` via the orchestrator, phases 9–10)
  remains the "full" LLM answer; this phase is the offline tier,
  delivered in the meantime.
- **Deliverable**: `inf_training_answer` + 8 contract tests
  (`test_contract` 44/44 OK), CHANGELOG up to date.
- **Acceptance**: `make check` green; in `--batch` on a known NDJSON
  cache, `/reply <question>` returns `answer (anchored on <url>): <short
  sentence>` and never the raw dump.
- **Depends on**: nothing (works offline); eventually replaced by
  phases 9–10 when `/db` + `/llm1…N` are served.

---

## 6. Technical constraints and conventions

- **Language of code and comments**: English, Claude Delannoy style
  (abundant comments), consistent with `neuron-translator` and
  `orchestrator-translator`.
- **C23 / POSIX.1-2008**, Hurd libraries (`trivfs` for the MVP,
  `netfs` for the full section 3.4 tree).
- **Zero allocation in hot paths**: display paths reuse pre-allocated
  buffers, consistent with the stack's performance choices.
- **Multitasking and multi-user**: the translator must accept several
  users **simultaneously** — one prompt, one request and one session
  per user, without interference between them; no unprotected global
  state may serialize users; in remote mode, one `inference` server
  per SSH session (section 3.5) carries this requirement, the `/db`
  key registry serving several named users at once.
- **No TUI dependency**: ANSI + `termios` only; `NO_COLOR` and
  non-TTY outputs disable all decoration.
- **Zero encryption library**: remote mode invokes the `ssh` binary
  (OpenSSH) and delegates the whole secure transport; local mode and
  the translator alone have no network dependency.
- **Silent interface on the translator side, narration on the client
  side**: `/inference` only exposes interpretable data.
- **Network errors ≠ POSIX errors**: a non-200 HTTP status seen in a
  result is information displayed in info color (the `httpfs`
  philosophy), never an interface error.
- **SSH keys: standard OpenSSH**; the private part never leaves the
  user's machine, only public keys are registered in the PostgreSQL
  registry.
- Each translator stays replaceable: the interface knows only the
  mount points and the contracts, never the stack's binaries.

### Unit testing strategy

- **Minimal home-made harness**: `CHECK` macros and counters in
  C23/POSIX, zero external framework — same convention as
  `tests/test_neuron.c` (`neuron-translator`) and the
  `httpfs-translator` suite; `make check` is the standard target,
  required by the acceptance criteria.
- **The extraction core first**: URL detection, task detection,
  parameter extraction — pure POSIX, no terminal, testable on any
  machine like the neuron core; tests derive from the frozen contract
  (the section 3.3 JSON), never from the implementation.
- **The POSIX contract is the first test**:
  `echo … | tee /inference/prompt && cat /inference/request` is part
  of the suite, run on the actually mounted translator.
- **Client without parasitic decoration**: tests via
  pseudo-terminals; on non-TTY output (pipe or file), no ANSI code
  may leak, `NO_COLOR` is respected.
- **Isolated remote mode**: test sshd on loopback (refused key, hot
  revocation, session cut) — never a real network in the suite.

---

## 7. Synthetic milestones

| Phase | Content | Depends on |
|---|---|---|
| 0 | Specification, JSON trio, tree, remote SSH mode, keys | — |
| 1 | MVP translator: prompt → `request` (local mode) | 0 |
| 2 | Client `inference`: input, `$EDITOR`, narration | 1 |
| 3 | Colors, animations, highlighting, streaming | 2 |
| 4 | End to end with `orchestrator-translator` | 1–3, orchestrator 1–3 |
| 5 | Remote mode: SSH, per-session server, revocable keys, cluster | 0, 4 |
| 6 | History, `replay`, sessions | 2–4 |
| 7 | Hardening, Hurd CI, v1.0 | 1–6 |
| 8 | Remote production: reconnection/resume, multi-user, v1.1 | 5, 7 | orchestrator phase 7 |
| 9 | `>` prompt anchored in `/db`: grounding, citations, `grounded:"empty"` | 0, 3 | data-base 3, orchestrator 3–5 |
| 10 | `/reply` and search served by `/db` (source of truth) | 9 | data-base 7 |
| 11 | Fidelity, grounding metrics, evaluator penalty | 9–10 | orchestrator 5 |

Phase 1 of this repo is a direct prerequisite of phase 3 of
`orchestrator-translator` (network acquisition): the two work
threads synchronize on the `/inference/request` contract frozen in
phase 0. Phase 5 (remote mode) depends on the key registry at
`data-base-translator` and invalidates no local contract: the JSON
trio `request`/`status`/`result` remains the invariant of both modes,
only the transport differs (local files or SSH channel).
