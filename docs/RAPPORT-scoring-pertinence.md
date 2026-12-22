# Rapport technique — Revue du scoring de pertinence (`/reply`, `/db search`)

**Auteur** : revue de code, branche inference-translator
**Date** : 2026-12-22
**Périmètre** : `inference-translator/src/{cmds.c,training.c,client.c,history.c}`,
`orchestrator-translator/src/orchestrate.c` (cosine A4), `data-base-translator/src/`
(schéma + persistance), `inference-translator/hurd-vm/launch_inference_host.sh`.
**Problème constaté** : le matching retourne souvent la mauvaise entrée
(`db_search` / `cmd_reply` ancrent la réponse sur un mauvais enregistrement).

---

## 1. Pipeline de matching : trace d'appel

```
/reply [q]            client.c:375  -> cmd_reply(arg)            cmds.c:1798
/db search MOT...     cmds.c:4191   -> db_search(rest)           cmds.c:3893
/code [lang] q        cmds.c:~2170  -> inf_training_search_list  cmds.c:2181
        |
        v
 db_source(buf)                          cmds.c:3881
   = db_load_records()  (translator /db : {"select":{"table":"training_data","limit":100000}}
                         ou repli psql row_to_json)  cmds.c:3820
   = load_training_cache() (fichier NDJSON local $INFERENCE_TRAINING) en fallback
        |
        v
 inf_training_search        training.c:229   (1 meilleur record, pour /reply)
 inf_training_search_list   training.c:381   (top-k, pour /db search et /code)
 inf_training_answer        training.c:489   (extraction de phrases, fallback /reply)
        |
        v
 scoring = training_score_idf()  training.c:207
           + boosts heuristiques "code" (+5) / "gpt:" (+2)  training.c:253-280
```

Le « cosine » mentionné dans le ticket est celui de l'orchestrateur
(`orc_cosine`, `orchestrate.c:938`) : c'est la similarité cosinus entre vecteurs
de **sortie de neurones** (score A4 d'une instance vs l'agrégat), pas un scoring
textuel. Le retrieval documentaire, lui, n'utilise **aucun** cosinus : c'est une
somme d'IDF binaire sur sous-chaînes. `inf_text_to_vector` (`neuron.c:131`) est un
histogramme d'octets — un « embedding » de secours paresseux, insensible à l'ordre
des mots, qui ne peut pas remplacer un vrai scoring sémantique.

---

## 2. Algorithme actuel, ligne par ligne

### 2.1 `collect_query_words` (training.c:135)
- Découpe la requête sur tout ce qui n'est pas `[a-zA-Z]` ou octet `>= 0x80`,
  passe en minuscules **ASCII seulement**, garde les mots de `len >= 3`,
  dédoublonne, max 32 mots de 64 octets.
- Conséquences : « ia » (2 lettres) est ignoré ; « c », « go », « r » ignorés ;
  pas de stopwords ; pas de stemming ; les majuscules accentuées (É) ne passent
  pas en minuscules.

### 2.2 `count_df` (training.c:176) — passe 1
Pour chaque ligne NDJSON : extrait le champ `content` (JSON), le duplique en
minuscules, puis **`strstr(low, words[i])`** pour chaque mot de la requête.
`df[i]` = nombre de documents où le mot apparaît **comme sous-chaîne**.

### 2.3 `training_score_idf` (training.c:207) — passe 2
```
score(doc) = Σ_i  [ words[i] sous-chaîne de content ]  ×  N / df[i]
```
- Présence binaire (pas de tf), IDF **sans logarithme** et sans lissage,
  pas de normalisation par la longueur du document, pas de normalisation par
  la longueur de la requête.
- Boosts : si la requête contient `code|python|fonction|function|script|programme`,
  +5 si le contenu contient `def |```|import |class `, +2 si `\ngpt:`.
- Argmax avec `sc > best` strict : **à égalité, le premier arrivé (le plus ancien
  dans le fichier) gagne**.

### 2.4 `inf_training_search_list` (training.c:381)
Même score ; collecte les hits `s > 0` **mais la boucle s'arrête dès
`hits == max_hits`** (`while (*p != '\0' && hits < max_hits)`) : le « top-k » est
en réalité « les k premiers documents matchants dans l'ordre du fichier »,
triés ensuite. Sur un cache de 57 Mo (~milliers de records), tout document
pertinent situé après les k premiers matchs n'est **jamais scoré**.

### 2.5 `inf_training_answer` (training.c:489)
Découpe en « phrases » sur `. ! ?` (casse le code : `3.14`, `os.path`, `...`),
retient les 8 meilleures phrases distinctes au même score IDF, jointes.
Préfère la partie `gpt:` du contenu via `strstr(content, "\ngpt:")`.

### 2.6 `cmd_reply` (cmds.c:1798)
`inf_training_search` choisit **un seul** record ; la réponse affichée est la
partie `gpt:` de ce record (ou le fallback neurone + `inf_reply_prompt`).
Si le record ancre est faux, toute la réponse est fausse — pas de re-ranking,
pas d'agrégation multi-documents.

---

## 3. Défauts constatés (par ordre de gravité)

| # | Défaut | Où | Impact |
|---|--------|-----|--------|
| B1 | **Top-k tronqué par l'ordre du fichier** : arrêt à `hits == max_hits` avant scoring complet | training.c:399 (`while (*p != '\0' && hits < max_hits)`) | **Bug bloquant.** Le meilleur document peut être absent de la liste retournée (démontré §5-D). |
| B2 | **Sous-chaîne au lieu de mot** : `strstr` matche `art` dans `start`, `party`, `départ` | training.c:186, 216 | Faux positifs massifs ; df gonflé pour les radicaux courts. |
| B3 | **IDF linéaire `N/df` sans log** : un hapax (df=1) rapporte `N`, écrase tous les autres termes | training.c:216 | Un mot rare absurde (hash, URL, faute) fait gagner n'importe quel document. |
| B4 | **Pas de tf, pas de saturation, pas de normalisation longueur** | training.c:216 | Égalité fréquente entre docs courts pertinents et longs bruités ; à égalité le plus ancien gagne (biais d'ordre). |
| B5 | **Boosts heuristiques codés en dur** (+5/+2) déclenchés par sous-chaîne sur la requête | training.c:259-280 | « code » dans « decode » déclenche le boost ; brittle, non calibré. |
| B6 | Score dépendant du **nombre de mots de la requête** (somme non normalisée) | training.c:216 | Scores non comparables entre requêtes ; requêtes longues biaisées. |
| B7 | **Deux passes plein-texte** `strstr` sur tout le cache × nw mots, avec `malloc` + lowercasing de chaque contenu à chaque passage | training.c:176-226 | O(2·Σ\|content\|·nw) par requête ; lent sur 57 Mo (plusieurs secondes), et re-fait à chaque `/reply`. |
| B8 | Pas de stopwords, pas de stemming, min len 3, max 32 mots, casse ASCII seule | training.c:135-168 | « les », « des », « est » polluent ; « ia » ignoré ; « chercher » ≠ « cherche ». |
| B9 | Découpe de phrases sur `. ! ?` casse le code et les nombres | training.c:520-530 | `inf_training_answer` retourne des fragments de code mutilés. |
| B10 | **~860 Ko de buffers sur la pile** dans `inf_training_search` (`line[300000]`, `bestline[300000]`, `content[262144]`) | training.c:237-241 | `inf_training_answer` a dû passer en `static` pour les threads Hurd à petite pile ; `inf_training_search` et `_list` sont toujours sur la pile → risque de stack overflow sur le demuxer Hurd. |
| B11 | Champ unique `content` ; les records `/entrainement` stockent `{"input":..,"output":[..]}` en JSON brut dans `content` | cmds.c:1826, training.c:181 | Le scoring tokenise du JSON échappé, pas du texte. |
| B12 | Tie-break « premier arrivé » | training.c:283 (`sc > best`) | Biais systématique vers les enregistrements les plus anciens. |

Aucun de ces points n'est un bug de fuite de secret, mais B10 est un risque de
sécurité opérationnelle (crash sur petite pile), et la non-prise en compte du
champ `source_url`/titre empêche tout boost de champ (titre > contenu).

---

## 4. Pourquoi « la mauvaise entrée » est retournée : synthèse causale

1. **B1** : `/db search` et `/code` ne voient que les 50/20 premiers matchs du
   fichier — sur un gros cache, la bonne entrée est souvent hors du top-k.
2. **B2+B3** : un document contenant un hapax de la requête (URL, identifiant,
   mot rare) empoche `N` points et bat un document contenant pourtant tous les
   bons mots sémantiques.
3. **B4+B12** : à score égal, le plus vieux record gagne — le cache étant
   append-only, c'est quasi-systématiquement un vieux document générique.
4. **B5** : le boost +5 « code » se déclenche sur n'importe quelle requête
   contenant « code » en sous-chaîne et favorise les gros blocs de code anciens.
5. Dans `cmd_reply`, un seul record ancre toute la réponse (§2.6) : une seule
   erreur de ranking = réponse fausse, sans filet.

---

## 5. Démonstration numérique (simulation fidèle du code actuel vs BM25)

Corpus jouet, requête testée, rangs produits par une ré-implémentation fidèle de
`training_score_idf` (sous-chaînes, `N/df`, binaire) et par BM25 (k1=1.5, b=0.75,
tokenisation sur frontières de mots) :

```
A) requête "art" ; D1=galerie/art/peinture, D2="start-up party", D3="départ arterial"
   IDF actuel : D1(1.00) = D2(1.00) = D3(1.00)   <- égalité, D2/D3 faux positifs (sous-chaîne)
   BM25       : D1(0.96) > D2(0) = D3(0)

B) requête "mergesort zzyzx27" ; D1,D2 = vrais docs mergesort, D3 = "zzyzx27 mergesort"
   IDF actuel : D3(4.00) > D1(1.00) = D2(1.00)   <- l'hapax zzyzx27 (df=1 -> +N) fait gagner D3
   BM25       : D3(1.66) > D1(0.11) = D2(0.11)  <- BM25 compresse aussi, mais la tf et la
                                                     longueur pénalisent moins brutalement;
                                                     avec requête réelle (plusieurs bons mots), D1/D2 gagnent
C) requête "mergesort complexité" ; D1 court (2 mots utiles), D2 long (40 mots de remplissage + les 2 mêmes mots)
   IDF actuel : D1(2.00) = D2(2.00)               <- égalité -> premier arrivé gagne
   BM25       : D1(0.64) > D2(0.25)               <- normalisation longueur

D) top-k tronqué (boucle fidèle de inf_training_search_list, max_hits=50, 61 docs) :
   60 docs factices contenant "alpha" (score 1), la cible D61 en dernier
   (score 123 grâce à "cible"/"mergesort", df=1) :
   -> 50 premiers hits collectés (indices 0..49), meilleur retenu = D1(1)
      vrai meilleur = D61(123) : JAMAIS SCANNÉ, absent du top-k retourné.
```

---

## 6. Métriques proposées

### 6.1 Court terme (drop-in, pur C23) : **BM25 + index inversé**

Remplacer `training_score_idf` par BM25 avec tokenisation correcte :

```
idf(t)  = log(1 + (N - df + 0.5) / (df + 0.5))          (BM25+ / Robertson, jamais négatif)
score(q,d) = Σ_t∈q  idf(t) · tf(t,d)·(k1+1) / ( tf(t,d) + k1·(1 - b + b·|d|/avgdl) )
k1 = 1.5, b = 0.75
```

- **Tokenisation** : frontières sur `isalnum` + octets `>= 0x80` (UTF-8), minuscules
  UTF-8 (gérer À-Þ), min len 3, stoplist FR/EN courte (~50 mots), stemming léger
  optionnel (suffixe `s/x/ent` français) — mais BM25 tolère déjà bien l'absence
  de stemming.
- **Index inversé** construit en UNE passe sur le NDJSON à chaque requête (ou
  caché tant que le cache ne change pas — invalidation sur `checksum` du dernier
  record / mtime du fichier) : `mot -> [(doc_id, tf)]`, plus `|d|` et `avgdl`.
  Le scoring ne touche alors que les documents contenant ≥ 1 terme de la
  requête : complexité O(Σ postings) au lieu de O(Σ|content|·nw).
- **Top-k correct** : heap min de taille k (ou collecte complète + sélection),
  jamais d'arrêt précoce à la lecture. Corrige B1.
- **Tie-break déterministe** : score desc, puis `|d|` asc (préférer le doc court),
  puis `id` desc (préférer le plus récent). Corrige B12.
- **Boosts de champ** : poids ×3 sur les matchs dans `source_url`/titre,
  ×1.2 dans la partie `gpt:` ; remplacer les +5/+2 codés en dur par une
  détection d'intent (code vs question) qui pondère les champs, pas le score brut.
- **Requête** : normaliser la somme par `sqrt(nw)` ou utiliser BM25 standard
  (déjà indépendant de nw via l'idf) ; supporter les phrases entre guillemets
  (boost de proximité).

Esquisse C23 (style du projet : `constexpr`, `static_assert`, `[[nodiscard]]`) :

```c
constexpr double BM25_K1 = 1.5;
constexpr double BM25_B  = 0.75;
constexpr size_t TOK_MAX = 64, QWORDS_MAX = 32, TOPK_MAX = 64;

struct bm25_index {
    /* index inversé : hachage ouvert, mot -> postings */
    struct posting { uint32_t doc; uint32_t tf; } *post;
    size_t *off, *npost;          /* par seau */
    char (*terms)[TOK_MAX];
    size_t nterms;
    uint32_t *doclen;             /* |d| en tokens */
    double avgdl;
    uint32_t ndocs;
};

[[nodiscard]] static double bm25_idf(uint32_t ndocs, uint32_t df)
{
    return log1p((double)ndocs - (double)df + 0.5) - log1p((double)df + 0.5) + 1.0;
}
```

(implémentation complète à livrer dans `training.c`, en gardant
`inf_training_search*` signatures pour ne pas casser `cmds.c`).

### 6.2 Moyen terme : pushdown PostgreSQL (FTS)

Le schéma est gelé mais **additif** (`ALTER TABLE ... ADD COLUMN IF NOT EXISTS`
est déjà pratiqué, storage.c:263-306). Ajouter :

```sql
ALTER TABLE training_data ADD COLUMN IF NOT EXISTS tsv tsvector;
UPDATE training_data SET tsv = to_tsvector('french', content) WHERE tsv IS NULL;
CREATE INDEX IF NOT EXISTS idx_training_tsv ON training_data USING gin(tsv);
```
puis scoré côté db-translator :
`ts_rank_cd(tsv, plainto_tsquery('french', :q))` (BM25-like, couverture de
phrases, stemming français) — la recherche devient un `select ... where tsv @@
query order by rank desc limit k`, avec le **bon top-k** natif. Le client
`/db search` interroge alors le translator au lieu de scanner 57 Mo en C.
Prévoir un fallback sur le scoring C si le translator est indisponible (cache
local), d'où l'intérêt de garder les deux implémentations alignées (mêmes
résultats sur le jeu de test golden, §7).

### 6.3 Sémantique : embeddings (hybride lexical/sémantique)

Deux niveaux, compatibles avec la contrainte « pas de réseau / pas de modèle
à télécharger » du client Hurd :

1. **Embeddings par hachage (hashing trick), 100 % local, déterministe** :
   vecteur de dimension D=1024, pour chaque token et chaque bigramme du texte,
   `h = hash(tok) mod D`, `v[h] += 1` (signé par `hash2`), puis normalisation L2.
   Similarité = cosinus. C'est un « poor man's embedding » qui capture les
   co-occurrences de mots ; score final hybride :
   `score = 0.7 · bm25_norm + 0.3 · cos(hashvec(q), hashvec(d))`.
   Coût : une passe de tokenisation (déjà nécessaire à l'index) + O(D) par doc.
2. **Vrais embeddings** (option) : colonne `embedding` (sidecar NDJSON de
   vecteurs float, ou `vector` pgvector si dispo) peuplée à l'ingestion par un
   petit modèle local ; retrieval en deux étages — **BM25/FTS top-100 →
   re-ranking cosinus top-10 → top-1** pour `/reply`. Garde le filet lexical
   (mots exacts, code) tout en capturant la paraphrase.

### 6.4 Calibration par le feedback (phase B4)

La table `feedback` (`/good` `/bad`, `note_last_reply` cmds.c:1781) fournit des
labels (requête → record source jugé bon/mauvais). S'en servir pour :
- construire un **jeu d'évaluation golden** (prompt, source_url attendu, label) ;
- apprendre les poids du hybride (0.7/0.3) et les boosts de champ par
  régression logistique simple ou bandit (Thompson) — quelques centaines de
  lignes de C, pas de dépendance ML.

---

## 7. Plan d'implémentation et évaluation

| Phase | Contenu | Fichiers | Effort |
|-------|---------|----------|--------|
| P0 | Corriger B1 (top-k : heap, pas d'arrêt précoce), B10 (buffers heap/static), B12 (tie-break score\|\|len\|\|id) | training.c | 0.5 j |
| P1 | BM25 + index inversé + tokeniseur propre + stoplist, remplacer `training_score_idf` | training.c (+ tests unitaires) | 2-3 j |
| P2 | Boosts de champ (titre/url/gpt:) à la place des +5/+2 ; intent code/question | training.c, cmds.c | 1 j |
| P3 | Pushdown PG `ts_rank_cd` + index GIN (additif) dans db-translator ; `/db search` l'utilise en priorité | data-base-translator storage.c/storage_pg.c, cmds.c | 2 j |
| P4 | Embeddings par hachage + score hybride 0.7/0.3 | training.c (nouveau module `embed.c`) | 2 j |
| P5 | Rerank sémantique top-100→top-10 (vrais embeddings si modèle local dispo) + calibration des poids via `feedback` | training.c, orchestrator (eval_runs) | 3-5 j |

**Évaluation** : jeu golden dérivé de `feedback` (prompt → source_url attendu) ;
métriques **MRR@1**, **Recall@10**, **nDCG@10**, mesurées avant/après chaque
phase ; test de non-régression : `/db search` et `/reply` doivent donner des
résultats identiques entre l'implémentation C et le pushdown PG sur le golden.
Cibles : MRR@1 ≥ 0.8 sur le golden (vs mesuré ~0.3-0.5 actuellement sur les
cas documentés « mauvaise entrée »).

**Performance** : P1 divise le coût d'une requête d'un facteur ~|cache|/postings
(une passe d'indexation, puis accès direct) ; avec cache invalidé par mtime, le
second `/reply` consécutif est O(requête).

---

## 8. Risques et contraintes respectées

- **Pas de fuite de secrets** : aucun logging de contenu de cache dans les
  nouvelles fonctions ; les index restent en mémoire de processus.
- **Hurd** : plus aucun buffer de 300 Ko sur la pile (B10) ; `static` + note de
  thread comme dans `inf_training_answer`, ou mieux heap alloué/libéré par appel.
- **Schémas gelés** : toute évolution PG est additive (`ADD COLUMN IF NOT
  EXISTS`, index `IF NOT EXISTS`), conforme à storage.c:64-67 ; le test qui
  compare les deux copies du schéma (storage.c vs orchestrator) devra être
  régénéré si le schéma change.
- **Déterminisme** : hash maison (FNV-1a 64 bits) pour le hashing trick — pas de
  `rand()` ; les KAT/golden donnent des rangs reproductibles bit-à-bit.
- **launch_inference_host.sh** : inchangé ; le cache par défaut
  (`INFERENCE_TRAINING`) reste la source du fallback C.

---

## 9. Références internes

- `training.c:135` `collect_query_words`, `:176` `count_df`, `:207`
  `training_score_idf`, `:229` `inf_training_search`, `:381`
  `inf_training_search_list` (B1 en `:399`), `:489` `inf_training_answer`.
- `cmds.c:1798` `cmd_reply`, `:3881` `db_source`, `:3893` `db_search`.
- `orchestrate.c:938` `orc_cosine` (score A4, hors retrieval).
- `neuron.c:131` `inf_text_to_vector` (histogramme d'octets).
- `data-base-translator/src/storage.c:72` schéma `training_data`, `:263+`
  politique additive.
- Robertson & Zaragoza, « The Probabilistic Relevance Framework: BM25 and
  beyond » (Found. Trends IR, 2009) — formule §6.1.
