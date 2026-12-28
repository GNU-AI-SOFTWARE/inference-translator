<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

Kanban of the Inference Translator, derived from the PLAN.md: one card
per task. Moving a card = moving it between the sections below. The
details of the deliverables and the acceptance criteria stay in
PLAN.md.
-->

# Inference Translator — Kanban

Derived from [`PLAN.md`](PLAN.md). Each card is prefixed by its phase;
the acceptance criteria of each phase are in the plan.

## To do
### Phase 11 — Fidelity, grounding metrics and measurement loop
- [ ] Grounding metrics in `/db/status` (resolvable citations, `empty`, latency) — served by data-base phase 7
- [ ] Penalty of unanchored outputs by the evaluator when `grounded: true` (orchestrator phase 5/7)
- [ ] Acceptance: on a labeled set, anchored answer > free answer in measured fidelity; metrics readable in pure POSIX

### Phase 10 — `/db` as source of truth for `/reply` and search
- [ ] `/reply [question]`: answer = neuron output (`output` field of `/db`, or re-execution of `/llm1…N` on the matching excerpts); queries `/db/training_data` directly (local NDJSON cache = simple read-only mirror)
- [ ] `/db search WORD…|list [N]|count` served by the database (data-base phase 7, bounded paginated reads)
- [ ] Acceptance: local cache emptied → `/reply` still answers from `/db`; `cat /db/training_data/<id>` verifies the citation

### Phase 9 — `>` prompt anchored in `/db` (grounding)
- [ ] Versioned contract extension: `request.params.grounded` + `params.context`, `result.sources` + `result.grounded` (`"empty"` if nothing in `/db`)
- [ ] Client: `?` prefix at the `>` prompt or `/grounded [question]` → keyword search in `/db/training_data` → `write /inference/params` → `/submit`
- [ ] Pure POSIX equivalent: `echo '{"grounded":true}' > /inference/params` + `echo … > /inference/prompt`
- [ ] Answer computed by the neuron: `?` prompt + vectorized `/db` excerpts (`inf_text_to_vector`) → `write /llm1…N/input` → read `Output:` (`inf_parse_neuron_output`), like `/entrainement`; {prompt, context, output} pair recorded back into `/db`
- [ ] Orchestrator: `params.context` distributed to the N instances `/llm1…N`, neuron outputs aggregated (majority vote), `sources` citations required when `grounded`
- [ ] Acceptance: `? …` prompt → LLM answer based solely on `/db` with `source_url`+checksum; without a match, `grounded: "empty"`; `make check` green

### Phase 8 — Production remote session (post-v1.0)
- [ ] Reconnection/resume: `request` frame replayed without duplicates in the database after a cut
- [ ] Simultaneous multi-users (one `inference-server` per SSH session, key registry for N users)
- [ ] Production UI: request progress, cluster state from `/orchestrate`


### Phase 3 — Rich interface: colors, animations, streaming
- [ ] Cluster mode: the JSON trio travels over a minimal SSH channel to the orchestrator of a Hurd cluster (2 to 5 nodes) — deferred with phase 5 (remote mode)

### Phase 4 — End-to-end integration with the orchestrator
- [ ] Full scenario: prompt (editor) → `request` → orchestrator (httpfs, N neuron-translator) → `result` displayed in streaming — blocked by phase 3 of `orchestrator-translator` (read of `/inference/request`); client side, `/submit` + `/watch` ready
- [x] Display of `status` (instances, states) as progress data and of `result` in streaming: `/watch` command (#54)

### Phase 5 — Remote mode: SSH, datacenter and local cluster
- [ ] `inference-server` process launched per SSH session (frames on stdio, no dedicated listening port)
- [ ] Registry of public SSH keys via PostgreSQL (`data-base-translator`): registration, `authorized_keys`, server-side revocation, refusal log
- [ ] Client: `inference --remote user@host`; without the option, local behavior unchanged

### Phase 6 — History and session ergonomics
- [x] Session line history persisting in `.history` (`$HOME/.history` by default, `--history FILE` / `$INFERENCE_HISTORY`), recall with up/down arrows like a TTY terminal, `/history` command (#56)
- [ ] Re-edition of a recalled entry in `$EDITOR` and re-submission (`/replay N`)
- [ ] `replay` command consistent with `/orchestrate`, without duplicating persistence (PostgreSQL stays the source)

### Phase 7 — Hardening, tests, CI
- [x] `test_client.sh` no longer SKIPs on Hurd: home-made pty fallback (`tests/ptyrun.c`, compiled on the fly) when `script(1)` is absent (util-linux does not build it on Hurd, Debian #807071); `INFERENCE_TEST_FORCE_PTYRUN=1` tests this path on Linux
- [ ] Deterministic translator tests (terminal-less POSIX suites), client tests via pseudo-terminals
- [ ] Remote mode tests: test sshd on loopback, refused key, hot revocation, session cut
- [ ] CI under QEMU GNU/Hurd, driven by [GNU-AI-SOFTWARE/mistral-vm-debian-hurd](https://github.com/GNU-AI-SOFTWARE/mistral-vm-debian-hurd)
- [ ] Documentation (`docs/interface.md`, `docs/remote.md`, `docs/architecture.md`)

## In progress

_(nothing)_

## Done

### Phase 3 — Rich interface: colors, animations, streaming
- [x] Syntax highlighting of the prompt and of JSON outputs (#49)
- [x] Animations: spinner during `/submit`, clean redisplay; UTF-8 backspace fixed (#49)
- [x] Training commands: `/learn` (#50), `/read-code` (#52), `/learn-code` (#53) — `/db` persistence (`training_data`, SHA-256 checksum)
- [x] `/reply` goes through the neuron when `/llm1…N` are mounted: question + anchor excerpt → `inf_text_to_vector` → `write /llmK/input` → read `Output:` (round-robin), fallback to the cache otherwise — precursor of phase 9 (`?` grounding)
- [x] `/reply`: the neuron output is also decoded to text (`inf_vector_to_text`, inverse of `inf_text_to_vector`) — noise as long as no `.nn` is loaded in `/llm1…N`
- [x] **External trainer delivered** — `scripts/train-from-db.py`: pairs from `/db` (psql) or the NDJSON cache → backprop on the sigmoid MLP (same forward/init as neuron-translator) → `.nn` v2 validated by the real C `network_load` → `load` into `/llm1…N`; loop `/db` → `.nn` → neuron → `/reply` closed
- [x] **Phase 10 started** — `/db` as source of truth: `/reply`, `/db search|list|count` read `/db` first (`/db/training_data` node, `select` protocol, `psql` fallback), local cache as backup; new `/db sync` (deduplicated merge by `checksum` in the cache)

### Phase 2 — The `inference` client: minimal UI
- [x] Colored banner, multi-line input (`termios`), base commands (`/editor`, `/task`, `/submit`, `/status`, `/quit`) (#11)
- [x] `$EDITOR` integration: compose the prompt in nano/vim/emacs, buffer read-back, re-submission (#12)
- [x] Narration of actions with the POSIX node concerned at each step (#13)

### Phase 0 — Specification and contracts
- [x] Freeze of the JSON trio `request`/`status`/`result` and of the `/inference` tree (SPEC.md §1–§2)
- [x] Freeze of remote mode: SSH transport (server command, session), frame format, `hello` handshake, version, registry of public SSH keys (SPEC.md §7)
- [x] Editor protocol: `$VISUAL` → `$EDITOR` → `nano` → `vi` resolution, temporary file, exit-code semantics (SPEC.md §5)
- [x] Palette and display conventions (ANSI codes, base themes, `NO_COLOR` setting) (SPEC.md §6)
- [x] Mount point convention: `/inference`, `/orchestrate` (SPEC.md §4)
- [x] Deliverable: `SPEC.md` + compilable skeleton (pure C23 core + 36/36 tests + ncurses `--cli` prototype)

### Phase 1 — MVP: the `/inference` translator (local mode)
- [x] Translator mounted via `settrans` on `/inference` (libnetfs, `ON_HURD`: `main-hurd.c` + `netfs-hooks.c`) — #7
- [x] `write` of the prompt on `/inference/prompt`; URL extraction (frozen regex) — #8
- [x] `read` of `/inference/request` (type 1), `/urls`, `/task`, `/status`, `/params`, `/version` — #9
- [x] Heuristic task detection (keywords), manual override via `/inference/task` — #10
- [x] Override reset: writing `auto` on `/inference/task` re-detects the task from the current prompt (`/task auto` client-side, Tab completion) — makes `test_posix.sh` idempotent on a persistent mount
