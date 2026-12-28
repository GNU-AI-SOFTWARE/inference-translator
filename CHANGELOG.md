<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Inference Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# CHANGELOG — Inference Translator

"Keep a Changelog" format, semantic versioning. The contracts frozen
in `SPEC.md` never change silently: any evolution goes through a
`version` bump.

## [0.2.2] — 2026-12-21

## [0.2.0] — 2026-12-08

### Fixed
- ingest-release.py: fail-closed on signatures (.sig without RELEASE_PUBKEY = rejection rc=4; unsigned release refused without --allow-unsigned); semantic version sorting; SQL escaping of repo/version
- train-from-db.py: load_nn rejects sparse v3; write_nn writes reset_potential at C offset 24 (the emitted .nn v5 reload correctly)

## [0.1.1] — 2026-11-22

## [Unreleased]

### Added (post-0.1.2)

- **Trainer v5 (C2)**: `train-from-db.py` emits `.nn` v5 (v4 payload +
  TRN5 trailer: lr, epochs, final loss), reads `agent://run-N`
  transcripts, `--archive` versions the model into `models`
- **Security**: the trainer is launched with fork/execvp (no more
  `system()`, no more shell injection via --out/--cache/--topology);
  bounded stdin stash
- `tests/test_security.sh`: injection regression + hostile inputs

### Added

- **LLM-style `/reply` even without a neuron**: when no `/llm<N>` is
  mounted, the answer is no longer the raw excerpt truncated to 2000
  characters: `inf_training_answer` (`src/training.c`) composes a short
  anchored answer from the best sentences (IDF score of the question
  words) of the matching NDJSON records, cited with their `source_url`.
  Passages without punctuation (transcripts) are windowed (~240
  characters) around the first word of the question, followed by "…".
  The raw dump remains the fallback if no sentence matches.

### Changed

- **Version reset to 0.1.0**: v1.0.0 had been cut by the tail of a failed
  bootstrap (before the versioning PRs were merged). `VERSION` goes
  back to 0.1.0, the `## [1.0.0]` section is removed and the `v1.0.0` tag
  deleted; iterative versioning restarts from 0.1.0 → 0.1.1 → …

### Fixed

- **Tests**: `test_posix.sh` no longer SKIPs 77 on non-Hurd hosts —
  the portable binary gains a `--root DIR` mode (`src/main.c`) that
  materializes the `inf_fs` node engine as files under `DIR`, and the
  test runs the same POSIX checks there (polled waits ~6 s, instant on
  a real mount). On Hurd, behavior unchanged. `src/cli.c`: `#ifndef
  INF_PROMPT_MAX` guard and `narrate()` without `strncpy` warnings
  (bounded memmove/memcpy).

- **Client**: `src/client.c` did not include `<config.h>`, so `VERSION`
  fell back to the hard-coded `"0.1.0"` — the client displayed 0.1.0
  while the translator displayed 0.1.1 (seen in the Hurd VM log).
  `PACKAGE_VERSION` from `config.h` is now used.

- **Build**: `install.sh` moved to `scripts/install.sh` — the root
  being autoconf's aux-dir, automake ≥ 1.17 turned "'install.sh' is an
  anachronism" into a hard error and broke `autoreconf -i` /
  `autogen.sh`. The tarball injected into the VM then shipped stale
  `Makefile.in` and `make` died on `missing automake-1.17` there.
  `Makefile.am`, `configure.ac`, `INSTALL.md`, `INSTALL-EN.md` updated.
- **hurd-vm**: `guest-inference.sh` now requires a complete pre-generated
  build system (`configure`, `Makefile.in`, `config.h.in` — marker
  `GUEST-BUILD-KO` otherwise) and normalizes timestamps after
  extraction: `make` never again tries to regenerate `configure` /
  `Makefile.in` in the guest (image without autotools).

- **Test pty (GNU/Hurd)**: `test_client.sh` failed on Hurd via ptyrun.
  Two Hurd mechanisms at play: (a) until something is written on the
  master, the slave side does not progress (variants that held stdin
  waiting for the child's first output produced completely empty pty
  sessions); (b) on clearing `ICANON`, the Hurd pty server may drop
  the canonical queue, hence the loss of the first piped line
  (`/submit` with an empty buffer). Fixes: `tests/ptyrun.c` goes back to
  immediate writes on the master (no more gate, no more poll timeout)
  with a `PTYRUN_DEBUG=1` mode; `src/client.c` drains before the raw
  `tcsetattr` the input that already arrived (`FIONREAD` + `read` in
  canonical mode, non-blocking) into a stash that `read_line` consumes
  first — the first piped line thus survives the flush.
  `tests/test_client.sh` dumps the pty captures (`cat -v`) into the log
  on failure. Verified locally (Linux): forced ptyrun and `script(1)` OK.

- **`tests/test_fs.c`**: the `version` node was compared to a
  hard-coded version (`"0.1.0"`) — the test broke at each bump
  (v1.0.0). It now expects the `VERSION` macro (via
  `PACKAGE_VERSION`/`config.h`), as rendered by `src/fs.c`. Verified:
  29/29 with `PACKAGE_VERSION` absent, `1.0.0` and `0.1.2`.

### Added

- **Iterative versioning**: `scripts/release.sh iterate` (automatic
  patch bump at each iteration: 0.1.0 → 0.1.1 → 0.1.2 …, `--all` for
  the whole stack), helper `scripts/version.sh` (`--next`, `--check`),
  doc `docs/VERSIONING.md` (section "Iterative versioning").
- **Phase 3 (rich client)**: syntax highlighting of the prompt and of
  JSON (`inf_json_highlight`, `inf_text_highlight`), spinner during
  `/submit`, colored statuses, UTF-8 backspace fixed (`del_char`),
  atomic line redraw.
- **`/learn [URL...]`**: records downloaded pages as training items in
  `/db` (table `training_data`: `source_url`, `http_status`, `content`,
  SHA-256 checksum anti-duplicate); `--db DIR` / `$INFERENCE_DB`,
  standalone SHA-256 and `inf_html_to_text` in the pure core.
- **`/read-code URL`**: language detection (extension then shebang)
  and colored preview (`inf_lang_detect`, `inf_code_highlight`);
  `inf_url_trim` removes trailing punctuation from URLs
  (`https://x.org,`).
- **`/learn-code URL`**: `/read-code` then persists the code into `/db`.
- **Phase 4 (client side) `/watch`**: watches `/orchestrate`
  (`--orchestrate DIR` / `$INFERENCE_ORCH`): status polling (type 2,
  instances displayed in color) until the terminal state, then the
  aggregated result (type 3) in colored JSON with `output` displayed
  typewriter-style and colored `confidence`. Reading the
  `/orchestrate/{status,result}` sub-nodes (phase 2+) with fallback to
  the phase 1 command protocol (`{"command":"status"}`). The interface
  never writes a run descriptor into `/orchestrate` (frozen contract).
- **JSON extraction** in the pure core: `inf_json_str_field`,
  `inf_json_num_field` (tests 51/51, contract 36/36 — 12 slash
  commands).
- **Phase 6 (session history)**: each accepted line is recorded in
  `$HOME/.history` (default; `--history FILE` /
  `$INFERENCE_HISTORY`, mode 0600, consecutive duplicate removal like
  `HISTCONTROL=ignoredups`) and recallable with **up/down arrows** like
  a TTY terminal (the current line is preserved then restored);
  **`/history`** command (13th slash command); pure core
  `inf_history_*` tested (64/64, contract 36/36 — 13 commands).
- **`/uptime`** (14th slash command): client version, translator
  version (read from `<mount>/version`) and session uptime; pure
  formatter `inf_format_uptime` tested (106/106, contract 36/36 — 19
  commands). Documentation up to date: `inference(1)` (options `--db`,
  `--orchestrate`, `--history`, commands `/learn` `/read-code`
  `/learn-code` `/watch` `/history` `/uptime`, up/down arrows,
  variables `INFERENCE_DB`/`INFERENCE_ORCH`/`INFERENCE_HISTORY`).
- **`/reply [question]`** (15th slash command): answers from training
  data — keyword search (`inf_training_search`) in the local NDJSON
  cache (`$INFERENCE_TRAINING`, default
  `$HOME/.inference-training.ndjson`), filled by `/learn`,
  `/learn-code` and `/entrainement`; `/entrainement` records answer
  with the neuron output (`output` field).
- **`/sigmoid`** (16th command): visualizes the state of the mounted
  `/llm1..N` neurons — current outputs read on each node, sigmoid
  activation and one ASCII bar per output (`inf_parse_neuron_output`,
  `inf_sigmoid`, `inf_sigmoid_render`, new module `src/neuron.c`).
- **`/entrainement URL|hf://… [dir]`** (17th command): downloads the
  page (ex. `https://huggingface.co/datasets`) **or an `hf://` repo**
  (ex. `hf://buckets/clairemariecoralie/cyber-security-bucket`, files
  downloaded into `[dir]`, default `./data`, like
  `hf sync ./data hf://…`), splits it into excerpts, passes each
  excerpt through the neuron-translator (deterministically vectorized
  `input` via `inf_text_to_vector`, output read), then records
  `{input, output, neuron}` in `/db` (`training_data`) and the local
  cache.
- **Automatic DNS**: on each added URL (`/fetch`, `/learn`,
  `/read-code`, `/learn-code`, `/entrainement`), the host is extracted
  (`inf_url_host`), and if it is neither a literal IP nor present in
  `/etc/hosts` (`inf_hosts_has`), it is added there after `getent`
  resolution — httpfs reaches the target even without working DNS in
  the VM (the "HTTP status: 0" of `/learn` on a DNS-less VM).
- **Machine info line**: at each prompt, a dimmed `CPU … | MEM …`
  line (`inf_client_stats_line`) is displayed between the prompt line
  and the rest of the window.
- **`/hf`** (18th command): `/hf list hf://…` lists the tree of a
  Hugging Face repo (buckets/datasets/models) via the HTTP API
  (`inf_hf_parse`, `inf_hf_api_url`, `inf_hf_resolve_url`,
  `inf_json_array_count`/`inf_json_array_object`); `/hf sync
  hf://buckets/<owner>/<bucket> ./local` downloads each file to the
  local folder (safe copy, no `..`) then **converts it into
  database-readable data**: splitting, SHA-256, `/db` `training_data`
  records + local cache. Works over pure httpfs (no need for the `hf`
  CLI installed via `curl -LsSf https://hf.co/cli/install.sh | bash`,
  which remains an alternative for large volumes).
- **`/db`** (19th command): database exploration/search —
  `/db status` (writes `{"status": true}` on `/db`, displays the answer),
  `/db search WORD...` (lists the matching records,
  `inf_training_search_list`), `/db list [N]`, `/db count`.

### Fixed

- **Memory shown at 100% on Hurd**: Mach `inactive` pages are now
  counted as available (`free_count + inactive_count`) in `/stats`
  **and** in the info line above the prompt.
- **`hf://buckets/…` broken URL side**: HF buckets are revision-less —
  `/api/buckets/<o>/<r>/tree/main` answers `[]` and
  `/buckets/<o>/<r>/resolve/main/…` answers 404. `inf_hf_api_url` now
  uses `…/api/buckets/<o>/<r>/tree?recursive=true` and
  `inf_hf_resolve_url` `…/buckets/<o>/<r>/resolve/<path>` for `buckets`
  (datasets/models keep `/tree/main` and `/resolve/main`). The
  `prefix` parameter being ignored by the bucket endpoint, sub-path
  filtering is applied client-side (`inf_hf_path_match`) in `/hf list`,
  `/hf sync` and `/entrainement hf://…`.
- **`/page` "Device or resource busy" between two consecutive fetches**:
  the httpfs remount on `/page` now does `settrans -g -f` then up to 6
  `settrans -a` attempts (on Hurd, removing the old translator can lag
  for an instant).
- **Client `/db` writes never processed**: the data-base translator
  only assembles a line on the final `\n` (`io_write`), and the client
  wrote its records without one — the `training_data` inserts were lost
  and the read returned the initial status slot (counters at 0). New
  `write_root_line` (adds the `\n`) used for all `/db` writes
  (`/db status`, `/db count`, training records). `/llmN` writes stay
  without `\n` (the neuron-translator processes each whole write).
- **HF listings truncated at 1000 entries**: the tree API paginates at
  1000 entries per page with a `Link: rel="next"` cursor — `/hf list`,
  `/hf sync` and `/entrainement hf://…` now follow all the pages
  (`inf_hf_link_next` + `inf_hf_array_merge`; read buffer raised to
  4 MB, one page is ~200 KB).
- **Narration of absolute paths** (`/sigmoid`, `/entrainement` on
  `/llmN`): `narrate()` prefixed `g_mount` (`→ read /inference//llm1`);
  new `narrate_path()` helper for paths outside the mount.
- **Auto DNS**: when `getent` fails and `/etc/resolv.conf` has no
  `nameserver` (QEMU user-net VM), the client adds `nameserver 10.0.2.3`
  then retries before giving up (with an explicit indication).
- **`/db count`** also queries the real `training_data` counter of the
  `/db` translator (`{"status": true}` instruction), in addition to the
  local cache.
- **`INF_JSON_MAX`**: sized from `INF_PROMPT_MAX`
  (`12 * INF_PROMPT_MAX + 64`) instead of a fixed 8192 — the JSON
  rendered in `/inference/request` is no longer truncated (invalid
  JSON) when the prompt is long.

### Changed

- **Module split** (one logical module per file):
  `src/client-core.c` → `client-core.c` + `training.c` + `text.c` +
  `stats.c` + `jsonlite.c` + `history.c`; `src/client.c` → `client.c` +
  `nodeio.c` + `cmds.c`; shared internals in `src/client_internal.h`.
  `src/Makefile.am` archives the whole pure core into `libinfcore.a`
  (`contract.c expr.c actions.c spinner.c fs.c client-core.c training.c
  text.c stats.c jsonlite.c history.c`); the manual compile lines of
  `SPEC.md` (sections 9, 11, 12) were updated accordingly.

## [0.1.0] — 2026-11-20

First public version (GNU AI 0.1.0).

### Added

- **Hurd `/inference` translator** (`inference-translator` on GNU/Hurd):
  canonical libnetfs structure (`netfs_startup` + `netfs_server_loop`),
  POSIX nodes of the v1 contract: `prompt`, `request`, `urls`, `task`,
  `params`, `status`, `version`. Writing `prompt` triggers the analysis
  (URL extraction, task inference) and the JSON request is read from
  `request`; `status` goes to `parsed`.
- **Interactive `inference` client** (pure POSIX, termios + ANSI, no TUI
  library): `inference [--mount DIR]`, commands `/editor`, `/task`,
  `/submit`, `/fetch`, `/status`, `/stats`, `/help`, `/quit`.
- **Line editing**: Tab completes (command or task), DEL erases, `\` at
  line start escapes the `/`, CSI arrows handled; display fixed in POSIX
  `cbreak` mode (no more "staircase").
- **`/fetch URL`**: mounts `httpfs` on `/page` via `settrans` and
  displays the HTTP status; on failure, displays the transport error
  read from `/page/headers` (`httpfs-error: ...`) and the translator
  state.
- **`/stats`**: real-time CPU/memory/IO display (one key to quit) +
  one-line status bar above the `>` prompt. On Hurd, CPU via
  `host_statistics(HOST_CPU_LOAD_INFO)` and memory via
  `host_statistics64(HOST_VM_INFO64)` (Mach `inactive` pages are
  counted as free); IO in `n/d` (no `/proc/diskstats` on Hurd).
- **Man page `inference(1)`** (installed by `make install`), with a
  "USING THE LLM (GNU AI STACK)" section.
- **`hurd-vm/`**: driver `hurd_vm.py` (CI copy of the image, e2fsck
  repair, grub.cfg patch `console=com0`, serial login, scripted
  execution in the guest, options `--ram/--fresh/--keep/--root-pass/--timeout`),
  scripts `guest-netfix.sh`, `guest-inference.sh`, `inject-src.sh`,
  `launch_inference.py` (mounts `/orchestrate`, `/inference`, `/web` then
  launches the client), CI workflow `.github/workflows/hurd-vm.yml`.
- **Portable binary** (off Hurd): `inference-translator --version`,
  `--help`, `--cli` ncurses prototype if detected.

### Fixed

- SIGSEGV of `/task` without argument.
- Client "staircase" display (replaced `cfmakeraw` with a standard
  POSIX `cbreak`).
- `/stats` and the status bar show `n/d` when the `/proc` counters
  are absent or empty (Hurd) instead of a misleading 0.
- Memory shown at ~100% on Hurd: Mach `inactive` pages are now counted
  as available.
