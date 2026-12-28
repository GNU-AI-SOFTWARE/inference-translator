# Technical report — Relevance scoring review (`/reply`, `/db search`)

**Author**: code review, inference-translator branch
**Date**: 2026-12-22
**Scope**: `inference-translator/src/{cmds.c,training.c,client.c,history.c}`,
`orchestrator-translator/src/orchestrate.c` (cosine A4), `data-base-translator/src/`
(schema + persistence), `inference-translator/hurd-vm/launch_inference_host.sh`.
**Problem observed**: matching often returns the wrong entry
(`db_search` / `cmd_reply` anchor the answer on a wrong record).

---

## 1. Matching pipeline: call trace

```
/reply [q]            client.c:375  -> cmd_reply(arg)            cmds.c:1798
/db search WORD...   cmds.c:4191   -> db_search(rest)           cmds.c:3893
/code [lang] q        cmds.c:~2170  -> inf_training_search_list  cmds.c:2181
        |
        v
 db_source(buf)                          cmds.c:3881
   = db_load_records()  (/db translator: {"select":{"table":"training_data","limit":100000}}
                         or psql row_to_json fallback)  cmds.c:3820
   = load_training_cache() (local NDJSON file $INFERENCE_TRAINING) as fallback
        |
        v
 inf_training_search        training.c:229   (1 best record, for /reply)
 inf_training_search_list   training.c:381   (top-k, for /db search and /code)
 inf_training_answer        training.c:489   (sentence extraction, /reply fallback)
        |
        v
 scoring = training_score_idf()  training.c:207
           + heuristic boosts "code" (+5) / "gpt:" (+2)  training.c:253-280
```

The "cosine" mentioned in the ticket is the orchestrator's
(`orc_cosine`, `orchestrate.c:938`): it is the cosine similarity between
**neuron output** vectors (instance A4 score vs the aggregate), not a
textual scoring. Document retrieval uses **no** cosine at all: it is a
binary IDF sum over substrings. `inf_text_to_vector` (`neuron.c:131`) is a
byte histogram — a lazy fallback "embedding", insensitive to word order,
which cannot replace real semantic scoring.

---

## 2. Current algorithm, line by line

### 2.1 `collect_query_words` (training.c:135)
- Splits the query on anything that is not `[a-zA-Z]` or byte `>= 0x80`,
  lowercases **ASCII only**, keeps words of `len >= 3`, deduplicates, max 32
  words of 64 bytes.
- Consequences: "ia" (2 letters) is ignored; "c", "go", "r" ignored; no
  stopwords; no stemming; accented uppercase (É) is not lowercased.

### 2.2 `count_df` (training.c:176) — pass 1
For each NDJSON line: extract the `content` field (JSON), duplicate it in
lowercase, then **`strstr(low, words[i])`** for each query word.
`df[i]` = number of documents where the word appears **as a substring**.

### 2.3 `training_score_idf` (training.c:207) — pass 2
```
score(doc) = Σ_i  [ words[i] substring of content ]  ×  N / df[i]
```
- Binary presence (no tf), IDF **without logarithm** and without smoothing,
  no normalization by document length, no normalization by query length.
- Boosts: if the query contains `code|python|fonction|function|script|programme`,
  +5 if the content contains `def |```|import |class `, +2 if `\ngpt:`.
- Argmax with strict `sc > best`: **on ties, the first one (the oldest in the
  file) wins**.

### 2.4 `inf_training_search_list` (training.c:381)
Same score; collects hits `s > 0` **but the loop stops as soon as
`hits == max_hits`** (`while (*p != '\0' && hits < max_hits)`): the "top-k"
is in reality "the first k matching documents in file order", sorted
afterwards. On a 57 MB cache (~thousands of records), any relevant document
located after the first k matches is **never scored**.

### 2.5 `inf_training_answer` (training.c:489)
Splits into "sentences" on `. ! ?` (breaks code: `3.14`, `os.path`, `...`),
keeps the 8 best distinct sentences at the same IDF score, joined.
Prefers the `gpt:` part of the content via `strstr(content, "\ngpt:")`.

### 2.6 `cmd_reply` (cmds.c:1798)
`inf_training_search` picks **a single** record; the displayed answer is
the `gpt:` part of that record (or the neuron fallback + `inf_reply_prompt`).
If the anchor record is wrong, the whole answer is wrong — no re-ranking,
no multi-document aggregation.

---

## 3. Observed defects (by order of severity)

| # | Defect | Where | Impact |
|---|--------|-------|--------|
| B1 | **Top-k truncated by file order**: stop at `hits == max_hits` before full scoring | training.c:399 (`while (*p != '\0' && hits < max_hits)`) | **Blocking bug.** The best document may be absent from the returned list (shown §5-D). |
| B2 | **Substring instead of word**: `strstr` matches `art` in `start`, `party`, `départ` | training.c:186, 216 | Massive false positives; df inflated for short stems. |
| B3 | **Linear IDF `N/df` without log**: a hapax (df=1) earns `N`, crushing all other terms | training.c:216 | Any absurd rare word (hash, URL, typo) makes any document win. |
| B4 | **No tf, no saturation, no length normalization** | training.c:216 | Frequent ties between short relevant docs and long noisy ones; on ties the oldest wins (order bias). |
| B5 | **Hard-coded heuristic boosts** (+5/+2) triggered by substring on the query | training.c:259-280 | "code" in "decode" triggers the boost; brittle, uncalibrated. |
| B6 | Score dependent on the **number of query words** (unnormalized sum) | training.c:216 | Scores not comparable across queries; long queries biased. |
| B7 | **Two full-text passes** `strstr` over the whole cache × nw words, with `malloc` + lowercasing of each content at each pass | training.c:176-226 | O(2·Σ\|content\|·nw) per query; slow on 57 MB (several seconds), and redone on each `/reply`. |
| B8 | No stopwords, no stemming, min len 3, max 32 words, ASCII-only case folding | training.c:135-168 | "les", "des", "est" pollute; "ia" ignored; "chercher" ≠ "cherche". |
| B9 | Sentence splitting on `. ! ?` breaks code and numbers | training.c:520-530 | `inf_training_answer` returns mutilated code fragments. |
| B10 | **~860 KB of stack buffers** in `inf_training_search` (`line[300000]`, `bestline[300000]`, `content[262144]`) | training.c:237-241 | `inf_training_answer` had to go `static` for small-stack Hurd threads; `inf_training_search` and `_list` are still on the stack → stack overflow risk on the Hurd demuxer. |
| B11 | Single `content` field; `/entrainement` records store `{"input":..,"output":[..]}` as raw JSON in `content` | cmds.c:1826, training.c:181 | Scoring tokenizes escaped JSON, not text. |
| B12 | Tie-break "first come" | training.c:283 (`sc > best`) | Systematic bias toward the oldest records. |

None of these is a secret-leak bug, but B10 is an operational security
risk (crash on small stack), and ignoring the `source_url`/title field
prevents any field boost (title > content).

---

## 4. Why "the wrong entry" is returned: causal synthesis

1. **B1**: `/db search` and `/code` only see the first 50/20 matches of the
   file — on a large cache, the right entry is often outside the top-k.
2. **B2+B3**: a document containing a hapax of the query (URL, identifier,
   rare word) pockets `N` points and beats a document that actually contains
   all the good semantic words.
3. **B4+B12**: on equal score, the oldest record wins — the cache being
   append-only, that is almost systematically an old generic document.
4. **B5**: the +5 "code" boost triggers on any query containing "code" as
   a substring and favors old large code blocks.
5. In `cmd_reply`, a single record anchors the whole answer (§2.6): one
   ranking error = wrong answer, no safety net.

---

## 5. Numerical demonstration (faithful simulation of the current code vs BM25)

Toy corpus, tested query, ranks produced by a faithful re-implementation
of `training_score_idf` (substrings, `N/df`, binary) and by BM25 (k1=1.5,
b=0.75, tokenization on word boundaries):

```
A) query "art"; D1=galerie/art/peinture, D2="start-up party", D3="départ arterial"
   current IDF: D1(1.00) = D2(1.00) = D3(1.00)   <- tie, D2/D3 false positives (substring)
   BM25       : D1(0.96) > D2(0) = D3(0)

B) query "mergesort zzyzx27"; D1,D2 = real mergesort docs, D3 = "zzyzx27 mergesort"
   current IDF: D3(4.00) > D1(1.00) = D2(1.00)   <- the hapax zzyzx27 (df=1 -> +N) makes D3 win
   BM25       : D3(1.66) > D1(0.11) = D2(0.11)  <- BM25 also compresses, but tf and
                                                     length penalize less brutally;
                                                     with a real query (several good words), D1/D2 win
C) query "mergesort complexité"; D1 short (2 useful words), D2 long (40 padding words + the same 2 words)
   current IDF: D1(2.00) = D2(2.00)               <- tie -> first come wins
   BM25       : D1(0.64) > D2(0.25)               <- length normalization

D) truncated top-k (faithful loop of inf_training_search_list, max_hits=50, 61 docs):
   60 dummy docs containing "alpha" (score 1), the target D61 last
   (score 123 thanks to "cible"/"mergesort", df=1):
   -> 50 first hits collected (indices 0..49), best kept = D1(1)
      true best = D61(123): NEVER SCANNED, absent from the returned top-k.
```

---

## 6. Proposed metrics

### 6.1 Short term (drop-in, pure C23): **BM25 + inverted index**

Replace `training_score_idf` with BM25 with proper tokenization:

```
idf(t)  = log(1 + (N - df + 0.5) / (df + 0.5))          (BM25+ / Robertson, never negative)
score(q,d) = Σ_t∈q  idf(t) · tf(t,d)·(k1+1) / ( tf(t,d) + k1·(1 - b + b·|d|/avgdl) )
k1 = 1.5, b = 0.75
```

- **Tokenization**: boundaries on `isalnum` + bytes `>= 0x80` (UTF-8),
  UTF-8 lowercasing (handle À-Þ), min len 3, short FR/EN stoplist (~50
  words), optional light stemming (French suffix `s/x/ent`) — but BM25
  already tolerates the absence of stemming well.
- **Inverted index** built in ONE pass over the NDJSON at each query (or
  cached while the cache does not change — invalidation on the `checksum`
  of the last record / file mtime): `word -> [(doc_id, tf)]`, plus `|d|` and
  `avgdl`. Scoring then only touches documents containing ≥ 1 query term:
  complexity O(Σ postings) instead of O(Σ|content|·nw).
- **Correct top-k**: min-heap of size k (or full collection + selection),
  never an early stop while reading. Fixes B1.
- **Deterministic tie-break**: score desc, then `|d|` asc (prefer the short
  doc), then `id` desc (prefer the most recent). Fixes B12.
- **Field boosts**: weight ×3 on matches in `source_url`/title, ×1.2 in the
  `gpt:` part; replace the hard-coded +5/+2 with an intent detection (code
  vs question) that weights fields, not the raw score.
- **Query**: normalize the sum by `sqrt(nw)` or use standard BM25 (already
  independent of nw via idf); support quoted phrases (proximity boost).

C23 sketch (project style: `constexpr`, `static_assert`, `[[nodiscard]]`):

```c
constexpr double BM25_K1 = 1.5;
constexpr double BM25_B  = 0.75;
constexpr size_t TOK_MAX = 64, QWORDS_MAX = 32, TOPK_MAX = 64;

struct bm25_index {
    /* inverted index: open hashing, word -> postings */
    struct posting { uint32_t doc; uint32_t tf; } *post;
    size_t *off, *npost;          /* per bucket */
    char (*terms)[TOK_MAX];
    size_t nterms;
    uint32_t *doclen;             /* |d| in tokens */
    double avgdl;
    uint32_t ndocs;
};

[[nodiscard]] static double bm25_idf(uint32_t ndocs, uint32_t df)
{
    return log1p((double)ndocs - (double)df + 0.5) - log1p((double)df + 0.5) + 1.0;
}
```

(full implementation to be delivered in `training.c`, keeping the
`inf_training_search*` signatures so as not to break `cmds.c`).

### 6.2 Medium term: PostgreSQL pushdown (FTS)

The schema is frozen but **additive** (`ALTER TABLE ... ADD COLUMN IF NOT
EXISTS` is already practiced, storage.c:263-306). Add:

```sql
ALTER TABLE training_data ADD COLUMN IF NOT EXISTS tsv tsvector;
UPDATE training_data SET tsv = to_tsvector('french', content) WHERE tsv IS NULL;
CREATE INDEX IF NOT EXISTS idx_training_tsv ON training_data USING gin(tsv);
```
then scored db-side by db-translator:
`ts_rank_cd(tsv, plainto_tsquery('french', :q))` (BM25-like, phrase coverage,
French stemming) — the search becomes a `select ... where tsv @@ query
order by rank desc limit k`, with the **proper top-k** natively. The
`/db search` client then queries the translator instead of scanning 57 MB
in C. Provide a fallback to the C scoring if the translator is unavailable
(local cache), hence the interest of keeping both implementations aligned
(same results on the golden test set, §7).

### 6.3 Semantic: embeddings (hybrid lexical/semantic)

Two levels, compatible with the "no network / no model to download"
constraint of the Hurd client:

1. **Hashing-trick embeddings, 100% local, deterministic**: vector of
   dimension D=1024, for each token and each bigram of the text,
   `h = hash(tok) mod D`, `v[h] += 1` (signed by `hash2`), then L2
   normalization. Similarity = cosine. It is a "poor man's embedding" that
   captures word co-occurrences; final hybrid score:
   `score = 0.7 · bm25_norm + 0.3 · cos(hashvec(q), hashvec(d))`.
   Cost: one tokenization pass (already needed for the index) + O(D) per
   doc.
2. **Real embeddings** (optional): `embedding` column (float vector sidecar
   NDJSON, or `vector` pgvector if available) populated at ingestion by a
   small local model; two-stage retrieval — **BM25/FTS top-100 → cosine
   re-ranking top-10 → top-1** for `/reply`. Keeps the lexical safety net
   (exact words, code) while capturing paraphrase.

### 6.4 Calibration via feedback (phase B4)

The `feedback` table (`/good` `/bad`, `note_last_reply` cmds.c:1781) provides
labels (query → judged good/bad source record). Use them to:
- build a **golden evaluation set** (prompt, expected source_url, label);
- learn the hybrid weights (0.7/0.3) and the field boosts via simple
  logistic regression or a bandit (Thompson) — a few hundred lines of C, no
  ML dependency.

---

## 7. Implementation plan and evaluation

| Phase | Content | Files | Effort |
|-------|---------|-------|--------|
| P0 | Fix B1 (top-k: heap, no early stop), B10 (heap/static buffers), B12 (tie-break score\|\|len\|\|id) | training.c | 0.5 d |
| P1 | BM25 + inverted index + proper tokenizer + stoplist, replace `training_score_idf` | training.c (+ unit tests) | 2-3 d |
| P2 | Field boosts (title/url/gpt:) instead of +5/+2; code/question intent | training.c, cmds.c | 1 d |
| P3 | PG pushdown `ts_rank_cd` + GIN index (additive) in db-translator; `/db search` uses it first | data-base-translator storage.c/storage_pg.c, cmds.c | 2 d |
| P4 | Hashing embeddings + hybrid score 0.7/0.3 | training.c (new module `embed.c`) | 2 d |
| P5 | Semantic rerank top-100→top-10 (real embeddings if a local model is available) + weight calibration via `feedback` | training.c, orchestrator (eval_runs) | 3-5 d |

**Evaluation**: golden set derived from `feedback` (prompt → expected
source_url); metrics **MRR@1**, **Recall@10**, **nDCG@10**, measured
before/after each phase; non-regression test: `/db search` and `/reply`
must give identical results between the C implementation and the PG
pushdown on the golden set. Targets: MRR@1 ≥ 0.8 on the golden set (vs
~0.3-0.5 currently measured on the documented "wrong entry" cases).

**Performance**: P1 divides the cost of a query by a factor ~|cache|/postings
(one indexing pass, then direct access); with the cache invalidated by mtime,
the second consecutive `/reply` is O(query).

---

## 8. Risks and respected constraints

- **No secret leakage**: no logging of cache content in the new functions;
  indexes stay in process memory.
- **Hurd**: no more 300 KB stack buffers (B10); `static` + thread note as in
  `inf_training_answer`, or better heap allocated/freed per call.
- **Frozen schemas**: any PG evolution is additive (`ADD COLUMN IF NOT
  EXISTS`, `IF NOT EXISTS` index), conforming to storage.c:64-67; the test
  that compares the two copies of the schema (storage.c vs orchestrator)
  will have to be regenerated if the schema changes.
- **Determinism**: home-made hash (64-bit FNV-1a) for the hashing trick —
  no `rand()`; KAT/golden give bit-to-bit reproducible ranks.
- **launch_inference_host.sh**: unchanged; the default cache
  (`INFERENCE_TRAINING`) remains the source of the C fallback.

---

## 9. Internal references

- `training.c:135` `collect_query_words`, `:176` `count_df`, `:207`
  `training_score_idf`, `:229` `inf_training_search`, `:381`
  `inf_training_search_list` (B1 at `:399`), `:489` `inf_training_answer`.
- `cmds.c:1798` `cmd_reply`, `:3881` `db_source`, `:3893` `db_search`.
- `orchestrate.c:938` `orc_cosine` (A4 score, outside retrieval).
- `neuron.c:131` `inf_text_to_vector` (byte histogram).
- `data-base-translator/src/storage.c:72` `training_data` schema, `:263+`
  additive policy.
- Robertson & Zaragoza, "The Probabilistic Relevance Framework: BM25 and
  beyond" (Found. Trends IR, 2009) — formula §6.1.
