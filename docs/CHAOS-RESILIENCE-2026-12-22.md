# Rapport de résilience — revue chaos du client `inference`

- **Date** : 2026-12-22 (UTC)
- **Auteur** : ingénieur chaos (revue demandée sur le code source)
- **Périmètre** : `inference-translator/src/{cmds.c,training.c,client.c,history.c}` (+ `nodeio.c`, `client-core.c`, `fs.c`, `netfs-hooks.c`, `rootmode.c`, `include/inference.h`), `orchestrator-translator/src/` (chemins `/llm*` et `/db`), `data-base-translator/src/` (trivfs + libpq), `inference-translator/hurd-vm/launch_inference_host.sh`.
- **Campagne exécutée** : `inference-translator/tests/chaos_client.sh` — bilan mesuré : **PASS=4, HANG=4, CRASH=0, INFO=5** (timeout 15 s/cas).
- **Blast radius** : campagne 100 % sur arbre factice `mktemp -d /tmp/gnuai-chaos.*` ; aucun montage réel touché ; kill-switch = `trap cleanup EXIT INT TERM` + `timeout` sur chaque invocation.

---

## 1. Carte des chemins d'E/S du client

Le client ne parle jamais RPC directement : tout passe par des `open/read/write` POSIX sur des nœuds :

| Chemin | Rôle | Code |
|---|---|---|
| `/inference/{status,prompt,request,...}` | soumission prompt, polling état | `nodeio.c: write_node/read_node`, `cmds.c: cmd_submit` (l.1238) |
| `/db` (racine) | protocole ligne JSON : write O_APPEND + read slot | `nodeio.c: write_root_line/read_root`, `cmds.c: db_store_and_report` (l.939), `db_load_records` (l.3820) |
| `/db/training_data` | lecture phase 2 | `cmds.c: db_load_records` |
| `/orchestrate` | commandes JSON + slots status/result | `nodeio.c: orch_command/orch_read`, `cmds.c: cmd_watch` (l.56), `cmd_conversation` (l.981) |
| `/llm1..16` (chemins **absolus**) | sondage + inférence neurone | `cmds.c: collect_neurons` (l.2329), `cmd_reply` (l.1800), `train_text` (l.2391) |
| `$INFERENCE_TRAINING` (NDJSON local) | cache de repli | `cmds.c: load_training_cache` (l.3797), `db_source` (l.3884) |
| psql (popen) | **dernier repli** si `/db` ne sert rien | `cmds.c: db_load_records` (l.3848-3876) |

**Constante clé** : `INF_PROMPT_MAX = 8192` (`inference.h:74`), `INF_JSON_MAX = 12*8192+64`.

---

## 2. Réponses aux trois scénarios

### 2.1 « Si `/db` tombe »

Quatre sous-cas, comportements **différents** :

| Sous-cas | Mécanisme | Comportement observé | Verdict |
|---|---|---|---|
| **PG mort, translator vivant** | `storage_pg.c: ensure_connected()` (l.339) reconnecte paresseusement ; `ops.c` renvoie EIO sur insert, slot `status` reste lisible (`"connected": false`) | test C12 : `{"connected": false, ...}` immédiat ; insert → EIO propre, le translator **ne meurt pas** | ✅ PASS |
| **Démonté proprement** (`settrans -g /db`) | `open` → ENOENT, `write_root_line` échoue | `"/db injoignable (No such file...)"` + pour `/db count` repli sur le cache local | ✅ PASS |
| **Nœud présent mais translator tué/gelé** (kill -9 du translator monté sur Hurd, ou FIFO côté hôte) | `write_root`/`read_node_m` (`nodeio.c:57,91`) : `open`/`read`/`write` **bloquants, sans aucun timeout** | tests C2/C3 : **HANG**, tué par `timeout` (rc 124) | ❌ HANG |
| **Nœud = fichier ordinaire** (pompe morte côté hôte `launch_inference_host.sh`, ou `touch /db`) | `write_root` utilise `O_CREAT` → recrée le nœud ; `read_root` relit **la requête qu'on vient d'écrire** | tests C1a/C4 : **faux positif**, le client affiche `db: {"status": true}` (sa propre commande) comme réponse | ⚠️ INFO |

**Finding majeur — repli psql sans timeout ni limite** (C1b, ❌ HANG) : si `/db` ne sert aucune lecture, `db_load_records` (`cmds.c:3848`) termine par `popen("sudo -u postgres psql -d gnuai -tA -c 'select row_to_json(t) from training_data t order by id'")` — **sans LIMIT, sans timeout**. Mesure sur ce poste : **35,8 s** pour 1 364 315 lignes, buffer BSS de 128 Mo (`cmds.c:1807`). Le client paraît gelé puis rame (recherche BM25 sur 128 Mo par `/reply`).

**Côté orchestrateur** : le spool de repli (`orchestrate.c:3551-3610`, `spool_pending_line`/`replay_pending_spool`) couvre les écritures qui **échouent vite** (EIO) — ✅ bien. Mais `db_roundtrip` (`storage_db.c:152`) est un write+read **bloquant sans timeout** : un `/db` gelé (pas absent) bloque le worker indéfiniment et le spool ne se déclenche jamais (le write n'a pas retourné). Les lectures `/llm*` de l'orchestrateur, elles, ont un vrai timeout (`instio.c: ORC_INST_READ_TIMEOUT_MS = 30000` ms, poll O_NONBLOCK + retry 1× + incident journalisé dans `scheduler.c:121-155`) ✅.

### 2.2 « Si `/llm1` ne répond pas »

| Sous-cas | Comportement | Verdict |
|---|---|---|
| `/llm1` **absent** (ENOENT) | `collect_neurons` (l.2337) saute la sonde ; `cmd_reply` repli cache « réponse (ancrée sur …) » | ✅ PASS (test C5) |
| `/llm1` **monté mais muet/corrompu** | sonde `read_root("/llm1")` (l.2342, 2554) ou `read_root` post-write dans `cmd_reply` (l.1864) : `read()` bloquant sans timeout → **client gelé** (même mécanisme que C3, chemins absolus `/llm1` non relocalisables via `--mount`) | ❌ HANG |
| `/llm1` répond du **garbage** | `nv == 0` → « neurone indisponible — repli sur le cache » (l.1917) | ✅ gracieux |
| Aucun neurone, pas root | `ensure_ephemeral_neuron` (l.2545) tente `system("settrans …")` → échoue → `nllm==0` → abandon propre | ✅ gracieux |

Note : l'orchestrateur, lui, ne se bloque pas sur un `/llm` gelé (poll 30 s, `instio.c:322-380`) et journalise l'incident — le **client est le seul point de blocage** sur la flotte LLM.

### 2.3 « Si le prompt fait 1 Mo »

- **Client (batch)** : `fgets(line, 8192)` découpe la ligne de 1 Mo en ~123 chunks ; `handle_line` (`client.c:362`) refuse tout chunk avec `g_blen+llen+1 >= 8192` → seul le **dernier chunk < 8191 o est gardé** (test C6 : 1 Mo → **699 octets soumis**), troncature **silencieuse**. Test C7 : 2×5000 o → 5001 soumis, 2ᵉ ligne ignorée sans message.
- **Client (interactif)** : `read_line` plafonne à 8191 o/ligne, `g_buf` à 8192 o — idem, silencieux.
- **Serveur `/inference`** : `fs.c:112-115` tronque à `INF_PROMPT_MAX-1` = **8191 o** (test C10 : 1 Mo → `request.prompt` = 8191 o, pas de crash) ✅ borné.
- **`/db`** : ligne > `DBT_MAX_LINE` (256 Ko, `contract.h:28`) → réponse `{"invalid":"toolong"}` et rejet propre (`trivfs-hooks.c:318-336`) ✅. **Mais** côté client, un record `/learn` de page > ~50 Ko produit un JSON échappé qui dépasse `rec[300000]` (`cmds.c:676`) → `snprintf` tronque → JSON invalide envoyé → réponse `invalid` : **donnée perdue silencieusement** (pas de crash).
- **Historique** : `inf_history_load` (`history.c:99`) realloc dynamique → ligne 1 Mo OK en mémoire ; mais `inf_history_append` (l.155) relit la dernière ligne avec `fgets(INF_HIST_LINE_MAX+1 = 4097)` → au-delà, comparaison sur un fragment → **doublons** possibles ; et la lecture du fichier entier à chaque append est en O(n²) sur la session.

---

## 3. Findings classés

| # | Sévérité | Finding | Preuve | Réf. code |
|---|---|---|---|---|
| F1 | 🔴 **haute** | Aucune timeout sur `read_node_m`/`write_root`/`orch_read` : nœud présent mais gelé = client bloqué **indéfiniment** | C2, C3, C9 (rc 124) | `nodeio.c:57,91,196,258` |
| F2 | 🔴 **haute** | Repli `popen(psql … select row_to_json …)` sans LIMIT/timeout : ~36 s mesurés sur 1,36 M lignes, 128 Mo en BSS | C1b | `cmds.c:3848-3876`, `cmds.c:1807` |
| F3 | 🟠 moyenne | `O_CREAT` sur les racines de mounts (`write_root`, `write_node_m`, fallback `orch_read`) recrée un nœud absent → **faux positifs** (réponse = écho de la requête) | C1a, C4, C8 | `nodeio.c:64,157,186` |
| F4 | 🟠 moyenne | Pas de détection de réponse **stale** : `db_store_and_report` lit le slot juste après le write, peut afficher la réponse précédente (seul `orch_command` compare au baseline, `nodeio.c:246-285`) | code review | `cmds.c:939-975` |
| F5 | 🟠 moyenne | Troncature silencieuse du prompt à 8191 o (batch : chunks fgets ignorés) | C6, C7, C10 | `client.c:362`, `fs.c:112` |
| F6 | 🟡 faible | Records `/learn` > ~50 Ko → JSON tronqué dans `rec[300000]` → `invalid` côté `/db`, perte silencieuse | code review | `cmds.c:676`, `cmds.c:2035` |
| F7 | 🟡 faible | Orchestrateur : `db_roundtrip` sans timeout — `/db` gelé bloque le worker ; le spool ne couvre que les échecs rapides | code review | `storage_db.c:152-243`, `orchestrate.c:3666` |
| F8 | 🟡 faible | `inf_history_append` : dedup sur fragment si ligne > 4096 o, et relecture O(n) du fichier à chaque append | code review | `history.c:155-190` |
| F9 | 🟢 OK | Translator `/db` : PG mort → `connected:false` lisible, EIO propre, reconnect lazy, jamais de crash | C12 | `storage_pg.c:339`, `ops.c`, `trivfs-hooks.c:303-310` |
| F10 | 🟢 OK | Orchestrateur : sondes `/llm*` avec poll 30 s + retry + incident ; autoscaler idle | code review | `instio.c:30-35`, `scheduler.c:121` |
| F11 | 🟢 OK | `launch_inference_host.sh` : lock `flock -n` par uid, cluster PG jetable sur port libre, `pg_ctl stop -m immediate` au cleanup | code review | `hurd-vm/launch_inference_host.sh:63-115` |
| F12 | 🟡 faible | Pas de handler signal en mode `--batch` (handler posé seulement en interactif) ; `on_signal` fait `_exit(0)` (masque SIGTERM) | C11 | `client.c:96-101, 471-475` |

---

## 4. Plan de tests de chaos (reproductibles) pour le client

Implémentation livrée : **`inference-translator/tests/chaos_client.sh`** (13 cas, `CHAOS_ONLY=` pour filtrer, `CHAOS_TIMEOUT=` pour le timeout, verdicts PASS/HANG/CRASH/INFO). Hypothèses, injections, métriques :

| Cas | Hypothèse | Injection | Métrique / critère |
|---|---|---|---|
| C1a/C4 | « /db absent ou pompe morte → message clair » | `rm $T/db` ; fichier ordinaire | attendu : `injoignable` + rc 0 ; **observé : faux positif écho** (F3) |
| C1b | « repli psql borné » | `/reply` avec `/db` absent | MTTR ; **observé ~36 s / 1,36 M lignes, pas de timeout** (F2) |
| C2 | « write vers nœud gelé ne bloque pas » | FIFO sans lecteur sur `$T/db` | timeout 15 s ; **observé HANG** (F1) |
| C3 | « read vers nœud muet ne bloque pas » | FIFO tenu ouvert (`exec 8<>`) | **observé HANG** (F1) |
| C5 | « /llm1..16 absents → repli cache » | aucun `/llm*`, `/db/training_data` servi | ✅ PASS, réponse ancrée cache |
| C6/C7 | « prompt 1 Mo rejeté proprement » | ligne 1 Mo en batch ; 2×5000 o | **observé : 699 o / 5001 o, troncature silencieuse** (F5) |
| C8/C9 | « /orchestrate absent/muet » | `rm $T/orch` ; FIFO sur `$T/orch` | C8 : faux positif écho (F3) ; C9 : **HANG** (F1) |
| C10 | « prompt 1 Mo côté serveur tronqué sans crash » | write 1 Mo sur nœud `prompt` du moteur `--root` | ✅ 8191 o, pas de crash |
| C11 | « SIGTERM en batch » | kill -TERM mid-batch | rc 0/143, pas de fuite de processus |
| C12 | « PG mort, translator vivant » | `db-translator --conninfo` vers port fermé | ✅ `connected:false`, EIO, survie |

**Extensions Hurd (VM `mistral-vm-debian-hurd`) à rejouer en vrai** : `settrans -g /db` (démontage propre) ; `kill -9 $(pidof db-translator)` avec le nœud toujours monté (RPC gelé → reproduit F1 côté Hurd) ; `kill -STOP` sur postgres (translator bloque dans `PQexec` → io_write jamais répondu) ; `tc qdisc add dev eth0 root netem delay 5000ms` + `loss 30%` pendant `/entrainement hf://…` ; kill d'un pump `llm$i` de `launch_inference_host.sh` (32 boucles `sleep 0.05`, réponse canned périmée → F4).

**Arrêt d'urgence documenté** : `trap cleanup EXIT INT TERM` + `timeout $TMO` par invocation + `pkill -f gnuai-chaos` ; aucun cas ne touche hors de `$WORK`.

---

## 5. Correctifs recommandés (par priorité)

1. **Timeouts partout côté client** (F1) : reprendre le pattern d'`instio.c` (open `O_NONBLOCK` + `poll()` 100 ms, budget global ex. 5 s, `errno=ETIMEDOUT`) dans `read_node_m`, `write_node_m`, `write_root`, `orch_read`/`orch_command` (le poll borné existe mais chaque `read_node_m` interne peut bloquer). Un `alarm()` global par commande slash est une alternative cheap.
2. **Ne jamais `O_CREAT` sur une racine de mount** (F3) : ouvrir les nœuds de service sans `O_CREAT` (ou tester `lstat` + exclure S_ISREG) ; un nœud absent doit produire ENOENT, pas un fichier écho.
3. **Détection de staleness** (F4) : numéro de séquence/horloge dans le protocole ligne (`{"seq":N,…}` renvoyé par le slot) — `db_store_and_report`/`db_status` attendent `seq > seq_envoyé` avec timeout, comme `orch_command`.
4. **Bornière le repli psql** (F2) : `LIMIT` + `statement_timeout` (`PGOPTIONS='-c statement_timeout=5000'`) + `timeout` sur le `popen` ; préférer le cache NDJSON local d'abord si `/db` est connu mort (circuit breaker : après N échecs EIO, ne plus tenter psql pendant T secondes).
5. **Prompt volumineux** (F5/F6) : avertir explicitement à la troncature (`"prompt tronqué à 8191 o"`), refuser proprement > `INF_PROMPT_MAX` en batch (ligne non splittée : lire jusqu'au `\n` et rejeter), et dimensionner `rec`/`ein` à `6×INF_PROMPT_MAX` ou rejeter avant échappement (F6).
6. **Orchestrateur** (F7) : `poll`+`SO_SNDTIMEO`-équivalent sur `db_roundtrip` (fd du nœud en O_NONBLOCK + poll 5 s) ; si le write bloque, spooler quand même (timeout = échec).
7. **Historique** (F8) : dedup par hash de la dernière ligne lue en entier (lire en arrière par blocs), ou `fstat` + lecture du tail borné.

---

## 6. Bilan de campagne (2026-12-22, ce poste)

```
PASS=4  HANG=4  CRASH=0  INFO=5   (timeout 15 s/cas)
HANG: C1b (psql sans timeout), C2 (write wedged), C3 (read wedged /db), C9 (read wedged /orch)
INFO: C1a/C4/C8 (faux positifs écho), C6/C7 (troncature silencieuse 1 Mo)
```

**Conclusion** : le client `inference` ne crash jamais (0 CRASH), dégrade gracieusement quand les dépendances sont *absentes* ou *en erreur rapide* (cache local, messages « injoignable »), mais **gèle indéfiniment dès qu'un nœud est présent et muet** (F1) et **bloque des dizaines de secondes sur le repli psql illimité** (F2). La résilience perçue dépend donc crucialement du mode de panne de `/db` et `/llm1` — exactement ce que la campagne C1–C12 documente.
