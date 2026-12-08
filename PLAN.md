<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Inference Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# Inference Translator — Projet et feuille de route

`inference-translator` est la **couche d'interface homme-machine** de
la pile GNU AI pour GNU/Hurd, dans l'esprit d'un agent de code en
ligne de commande : il reçoit les prompts de l'utilisateur, compose
avec n'importe quel éditeur de texte (`$EDITOR` : nano, vim, emacs,
tout éditeur en ligne de commande), explique ce qu'il fait à chaque
étape, et expose le résultat sous forme **structurée** (requête,
statut, résultat) à
[orchestrator-translator](https://github.com/gnu-ai/orchestrator-translator).
Il ne fait ni calcul neuronal, ni requête réseau applicative, ni
persistance lui-même : il traduit l'intention de l'utilisateur en
requête POSIX — ou en trames JSON transitant par une session **SSH**
chiffrée quand GNU AI tourne dans un **datacenter ou un cluster
local**, accessible avec une **clé SSH nominative par utilisateur**.

Licence : GPLv3 ou version ultérieure. Langage : C23, POSIX.1-2008,
interfaces Hurd (`trivfs` pour le MVP, `netfs` dès que l'arborescence
de commandes s'étoffe).

---

## 1. Rôle et positionnement

L'esprit Hurd est respecté : chaque responsabilité reste dans un
translator dédié, l'interface ne fait que **traduire** l'humain en
système de fichiers et réciproquement.

| Composant | Responsabilité | Lien |
|---|---|---|
| `inference-translator` | interface de dialogue : prompts, éditeur, couleurs, requêtes structurées, accès distant | ce dépôt |
| `orchestrator-translator` | coordination : scheduler, supervisor, evaluator, aggregator | gnu-ai/orchestrator-translator |
| `neuron-translator` | unité de calcul : réseau sigmoïde feedforward | gnu-ai/neuron-translator |
| `httpfs-translator` | transport pur HTTP → système de fichiers | gnu-ai/httpfs-translator |
| `data-base-translator` | persistance PostgreSQL | gnu-ai/data-base-translator |

### Les deux faces du même rôle

`inference-translator` est un **translator à deux faces** :

- **Face POSIX** (translator `/inference`) : un prompt soumis par
  `write` est stocké, analysé, et exposé en **requête structurée**
  lisible par `read`. C'est cette face que l'orchestrateur consomme —
  contrat gelé en phase 0, conforme à la section 3.3 du
  `PLAN.md` d'`orchestrator-translator`.
- **Face interactive** (client `inference`) : une IHM en ligne de
  commande, colorée et animée, qui explique ce qu'elle fait, laisse
  composer le prompt dans `$EDITOR`, et affiche le résultat agrégé
  en streaming dès que l'orchestrateur l'a produit.

Les deux faces partagent le même état : le client `inference` n'est
qu'un front-end qui lit et écrit dans `/inference`. Tout ce qui est
faisable en interactif l'est aussi en pur POSIX
(`echo "résume https://…" | tee /inference/prompt`).

### Les deux modes de déploiement

Le même contrat fonctionne dans deux situations, sans que le client
ne voie la différence :

- **Mode local** : tout tourne sur la machine ; le translator est
  monté par `settrans` sur `/inference`, l'orchestrateur sur
  `/orchestrate`, tout passe par le système de fichiers.
- **Mode distant** : la pile GNU AI (inference, orchestrateur,
  neurones, PostgreSQL) tourne dans un **datacenter ou un cluster
  local** ; l'utilisateur n'a localement que l'IHM, qui ouvre une
  **session SSH** vers le cluster (authentification par clé SSH
  nominative) ; les trames JSON du contrat transitent par le canal
  SSH.

L'invariant est le trio de requêtes JSON de la section 3.3 : en
local ce sont des fichiers lus dans `/inference` et `/orchestrate`,
en distant ce sont des trames portant exactement les mêmes objets.

---

## 2. Fonctionnalités principales

1. **Réception des prompts** : saisie multi-lignes interactive ou
   `write` POSIX sur `/inference/prompt`.
2. **Éditeur intégré** : composition du prompt dans n'importe quel
   éditeur de texte en ligne de commande via `$VISUAL`/`$EDITOR`
   (nano, vim, emacs, ed…), lancé sur un fichier temporaire ; le
   buffer est relu et re-soumis à la sortie de l'éditeur. Un éditeur
   en ligne de commande suffit : pas de TUI embarquée obligatoire.
3. **Explication des actions** : à la manière des agents CLI
   modernes (Mistral Vibe), chaque étape est narrée avant d'être
   exécutée — « je lis le prompt », « j'extrais l'URL https://… »,
   « je soumets la requête à l'orchestrateur », « j'attends le
   résultat agrégé » — avec le point de montage POSIX concerné.
4. **Trois requêtes JSON structurées** (le cœur du contrat,
   section 3.3) : `request` (prompt → requête structurée),
   `status` (suivi de l'exécution), `result` (réponse agrégée
   finale). Mêmes schémas en local (fichiers) et en distant
   (trames).
5. **Extraction structurée** : URLs (expression rationnelle), type de
   tâche (résumer, traduire, répondre, classer…), paramètres
   (langue, longueur, contraintes), exposés dans `request`.
6. **Interface en couleurs et animations** : code d'échappement ANSI
   (256 couleurs) directement via `termios` — pas de dépendance
   TUI externe. Bannière, spinner d'attente, barre de progression,
   réaffichage propre du prompt.
7. **Coloration syntaxique** : le prompt affiché distingue texte,
   URLs, commandes ; `status` et `result` sont colorés (clés,
   chaînes, nombres, états des instances).
8. **Affichage en streaming** : lecture incrémentale de `status`
   puis du `result` final (effet machine à écrire) ; les statuts
   intermédiaires sont affichés comme des données, non comme des
   erreurs.
9. **Mode distant datacenter/cluster** : le client ouvre une
   **session SSH** vers le cluster (`inference --remote
   utilisateur@hôte`) ; un processus serveur lancé par la session
   relaie le cycle `request` → `status` → `result` sur le canal
   chiffré. L'authentification repose sur des **clés SSH
   nominatives**, enregistrées par l'opérateur et **révocables côté
   serveur** sans redéploiement.
10. **Interface translator** : `/inference` reste pilotable en pur
    POSIX (`cat`, `tee`, `settrans`), donc scriptable et testable
    sans terminal ; le mode local n'a besoin ni de socket ni de clé.

---

## 3. Architecture et flux de données

### 3.1 Vue d'ensemble — mode local

```
   utilisateur ◄──────► client `inference` (IHM : couleurs,
        │                éditeur $EDITOR, animations, narration)
        │ read/write
        ▼
┌───────────────────────┐        read          ┌──────────────┐
│  inference-translator │ ─────────────────────►│ orchestrator │
│       (/inference)    │  requête structurée   │(/orchestrate) │
└───────────────────────┘                      └──────┬───────┘
        ▲                                              │ read
        │ read : status/result en streaming            ▼
        └────────────────────────────────  /orchestrate/{status,result}
```

### 3.2 Vue d'ensemble — mode distant (datacenter / cluster local)

```
  machine utilisateur            datacenter / cluster local
┌────────────────────┐   SSH     ┌─────────────────────────────┐
│ client `inference` │◄─────────►│ sshd ──► inference-serveur │
│ (IHM, éditeur,     │  trames   │ (processus lancé par session,│
│  couleurs)         │  JSON     │  aucun port d'écoute dédié)  │
└────────────────────┘           │   ▼                         │
   clé SSH nominative             │ /inference, /orchestrate,  │
   (ed25519, agent standard)      │ neurones, PostgreSQL       │
                                 └─────────────────────────────┘
```

L'orchestrateur poursuit ensuite son flux nominal (httpfs →
N neuron-translator → agrégation → PostgreSQL), décrit en section 3.2
de son `PLAN.md`. `inference-translator` ne connaît de l'orchestrateur
que les points de montage et les schémas du contrat — jamais les
binaires.

### 3.3 Les trois requêtes JSON (gelées en phase 0)

Le contrat repose sur **trois types de requêtes JSON**, identiques en
local (fichiers lus/écrits) et en distant (trames du protocole de la
section 3.5). Rien d'autre ne circule entre l'utilisateur et le
système.

**Type 1 — `request`** : le prompt traduit en requête structurée.
En local : `write` sur `/inference/prompt`, `read` de
`/inference/request`. En distant : trame `request` émise après le
`hello`.

```json
{
  "prompt": "résume https://example.org/article en 5 points",
  "task": "summarize",
  "urls": ["https://example.org/article"],
  "params": { "language": "fr", "points": 5 }
}
```

**Type 2 — `status`** : le suivi de l'exécution orchestrée. En
local : `read` de `/orchestrate/status` (et `/inference/status` pour
l'état de l'interface elle-même).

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

**Type 3 — `result`** : la réponse agrégée finale, seule sortie
« officielle » du système. En local : `read` de
`/orchestrate/result`.

```json
{
  "run_id": 42,
  "aggregate_strategy": "majority",
  "output": "1. … 2. … 3. …",
  "confidence": 0.87
}
```

L'orchestrateur y lit les URLs (qu'il confie à `httpfs-translator`),
la tâche et les paramètres ; il n'a **jamais** besoin d'interpréter
le langage naturel lui-même. La détection de tâche est heuristique et
remplissable explicitement via `/inference/task` ; en cas de doute,
`task` vaut `custom` et l'orchestrateur applique sa politique par
défaut.

### 3.4 Arborescence POSIX du translator `/inference`

```
/inference
├── prompt      (write)  prompt brut tel que soumis par l'utilisateur
│               (read)   dernier prompt en cours
├── request     (read)   requête structurée (type 1, JSON)
├── urls        (read)   URLs extraites, une par ligne, dans l'ordre
├── task        (r/w)    type de tâche : summarize | translate |
│                        answer | classify | custom ; écrire « auto » efface la surcharge
│                        (re-détection depuis le prompt courant)
├── params      (r/w)    paramètres additionnels (JSON, optionnel)
├── status      (read)   état : idle | composing | parsed | submitted
└── version     (read)   version et contrats supportés
```

### 3.5 Mode distant : SSH, protocole à trames et clés

Le mode distant délègue le transport à **OpenSSH** :

- **Session** : `inference --remote utilisateur@hôte` exécute
  `ssh utilisateur@hôte inference-serveur`. Le processus serveur,
  lancé par session, parle le protocole à trames sur les flux stdio
  du tunnel SSH et n'accède qu'aux fichiers `/inference` et
  `/orchestrate` du cluster.
- **Chiffrement et authentification : délégués à OpenSSH** — aucun
  port dédié à surveiller, aucun certificat à gérer, aucune
  bibliothèque de chiffrement liée au projet.
- **Trame** : en-tête fixe (type : `hello` | `request` | `status` |
  `result` | `error`, longueur de la charge) suivi d'une charge JSON
  — exactement les objets de la section 3.3 pour `request`, `status`
  et `result`.
- **Poignée de main** : à l'ouverture, le client envoie
  `hello { "version": 1 }` ; le serveur répond `accept` (avec sa
  `version`) ou `error`. Aucun secret ne transite dans le protocole :
  l'identité de l'utilisateur est celle de la clé SSH authentifiée
  par sshd.

**Clés SSH nominatives** :

- Clés SSH standard (ed25519 recommandé), une identité par
  utilisateur ; la partie privée ne quitte jamais la machine de
  l'utilisateur.
- **Enregistrées par l'opérateur** du datacenter/cluster dans le
  registre (`users`, `access_keys`) servi par
  `data-base-translator` ; le serveur `inference` **génère
  `authorized_keys` depuis ce registre** — seule source de vérité
  des accès distants.
- **Révocables côté serveur** : révoquer une clé dans le registre
  puis re-générer `authorized_keys` coupe l'utilisateur sans toucher
  les autres, sans redéploiement.
- Chaque échec d'authentification SSH est journalisé côté serveur
  (empreinte soumise, origine, horodatage) dans `auth_failures`,
  via `/db`.

### 3.6 Contrats d'interface (principe clé)

En local, chaque interaction passe par le système de fichiers, jamais
par des sockets ni des API propriétaires ; le canal SSH du mode
distant est l'unique exception, confiné au saut réseau. Les contrats
suivants sont gelés dès la phase 0, alignés sur la section 3.3 du
plan de l'orchestrateur :

| Contract | Échange |
|---|---|
| `utilisateur → inference` | `write` du prompt sur `/inference/prompt` (ou saisie via le client interactif) ; `read` de `status`, `request`. |
| `orchestrator → inference` | `read` de la requête structurée `/inference/request` (type 1). |
| `inference → orchestrator` | `read` de `status` (type 2) et `result` (type 3) sur `/orchestrate` ; l'interface n'écrit jamais dans l'orchestrateur. |
| `client → éditeur` | `fork`/`exec` de `$VISUAL` (sinon `$EDITOR`, sinon nano, sinon vi) sur un fichier temporaire ; relecture du buffer si code de sortie nul. Aucun éditeur ne nécessite de protocole dédié. |
| `client distant → serveur` | session SSH (OpenSSH) : trames `hello` puis `request`/`status`/`result`/`error` sur le canal chiffré ; identité portée par la clé SSH nominative authentifiée par sshd. |

---

## 4. Décisions de conception

### Pourquoi deux binaires (translator + client) ?

Séparer le translator `/inference` (sans terminal, sans état global,
testable par POSIX seul) du client `inference` (IHM) évite qu'une
interface utilisateur ne s'incruste dans un translator monté, et
permet d'utiliser l'un sans l'autre. C'est la convention Hurd
(à la manière de `settrans` et des translators qu'il pilote) : le
client ne fait que des `open`/`read`/`write` sur `/inference` et
`/orchestrate`.

### Pourquoi SSH en mode distant, et pas httpfs ni une socket dédiée ?

`httpfs-translator` est un transport **unidirectionnel de contenu
récupéré** (lecture de `content`/`headers`/`status`) : ni poignée
de main authentifiée, ni canal bidirectionnel, ni notification. Une
socket TCP dédiée exigerait de gérer nous-mêmes port d'écoute,
certificats et chiffrement. OpenSSH donne tout ce dont le mode
distant a besoin — chiffrement, authentification par clé, contrôle
d'accès, journalisation — et tourne déjà sur tout serveur : le
client invoque le binaire `ssh`, le serveur n'écoute sur aucun port.
Le contrat ne change pas : le canal SSH porte le **même trio JSON**
que le mode local. L'exception à « tout par le système de fichiers »
est confinée au saut réseau : côté cluster, le processus serveur ne
parle qu'aux fichiers `/inference` et `/orchestrate`.

### Chiffrement et authentification : délégués à OpenSSH

Le protocole de trames (en-tête + JSON) est défini ici ; tout le
reste — chiffrement du canal, authentification de l'utilisateur,
contrôle des tentatives — est délégué à OpenSSH. Aucune
cryptographie n'est écrite dans ce projet, aucune bibliothèque TLS
n'est liée : le mode distant n'exige que le binaire `ssh` sur le
poste utilisateur et `sshd` sur le cluster, standards du système.

### Clés SSH nominatives, révocables

Modèle choisi : les clés SSH standard de l'utilisateur, à la manière
d'un accès git — l'opérateur enregistre la clé **publique**
nominative dans le registre (PostgreSQL via
`data-base-translator`), le serveur génère `authorized_keys` depuis
ce registre, et révoquer une clé coupe l'utilisateur sans
redéploiement. Une clé n'identifie pas une machine : le même
utilisateur peut se connecter depuis plusieurs postes ; la révocation
le coupe de partout.

### Pas de bibliothèque TUI

Couleurs, curseur, spinner et effacements passent par des séquences
ANSI écrites directement sur le terminal, avec `termios` pour le mode
brut. Aucune dépendance à ncurses ou à un framework : le MVP doit
rester compilable avec la toolchain GNU/Hurd seule. La coloration
syntaxique est une table de règles minimale (URL, JSON, markdown
léger), pas un moteur complet.

### L'éditeur est un processus enfant, pas une dépendance

Lancer nano, vim, emacs ou tout autre éditeur est un simple
`fork` + `exec` sur un fichier temporaire sous `/tmp`, avec
ré-affichage du buffer édité. Aucune intégration spécifique : la
variable d'environnement standard fait le travail. Les éditeurs
graphiques ne sont pas requis ni exclus : ce qui compte est le code
de sortie et le fichier.

### Interface muette vs interface parlante

Le translator `/inference` ne raconte rien : il expose des données.
La narration (« je fais X ») est une responsabilité du client
interactif, qui affiche chaque étape avec le fichier POSIX concerné.
Ainsi un script consommant `/inference` n'a jamais à filtrer de
prose.

### Neutralité vis-à-vis de l'orchestrateur

`inference-translator` ne connaît que `/orchestrate` et les schémas
du contrat de phase 0. Il ne suppose ni le nombre d'instances, ni
l'existence de `httpfs` ou de PostgreSQL : ces détails restent dans
l'orchestrateur, conformément au principe « chaque translator reste
remplaçable ».

### Le cluster dès la phase 3 : un transport SSH minimal avant le mode distant complet

Le client `inference` peut piloter une pile **distante** dès la
phase 3 — le trio JSON transite par un canal SSH minimal vers
l'orchestrateur d'un cluster Hurd — bien avant la phase 5 (serveur
par session, clés révocables). Pourquoi ce placement : le trio
`request`/`status`/`result` est l'invariant **des deux modes**, et
le cluster est une propriété de la pile, pas une commodité d'accès.
Faire transiter le trio par SSH dès la phase 3 prouve le contrat
sur les deux transports (fichiers locaux, canal SSH) avant que
l'ergonomie du mode distant complet n'existe. La phase 5 n'ajoute
alors que la sécurité nominative (registre, révocation) et le
serveur par session — jamais de reprise du contrat lui-même.

---

## 5. Phases

Chaque phase a un livrable, des critères d'acceptation et une
dépendance explicite. La phase 3 d'`orchestrator-translator`
(acquisition réseau) dépend de notre MVP (phases 0–1) : ces deux
phases sont prioritaires.

### Phase 0 — Spécification et contrats (avant tout code)

- Gel du **trio de requêtes JSON** `request`/`status`/`result`
  (section 3.3) et de l'arborescence `/inference` (section 3.4).
- Gel du mode distant : transport SSH (commande serveur, arguments,
  session), format de trame, poignée de main `hello`, gestion de
  version, registre des clés publiques SSH.
- Protocole éditeur : ordre de résolution `$VISUAL` → `$EDITOR` →
  `nano` → `vi`, fichier temporaire, sémantique du code de sortie.
- Palette et conventions d'affichage (codes ANSI, thèmes de base,
  réglage `NO_COLOR`).
- Convention des points de montage : `/inference`, `/orchestrate`.
- **Livrable** : `SPEC.md` + squelette de code compilable.
- **Acceptation** : revue croisée des contrats avec
  `orchestrator-translator` — le `read` de `/inference/request` doit
  suffire à sa phase 3 sans modification de son code ; le registre
  des clés SSH (`users`/`access_keys`) validé avec
  `data-base-translator`.

### Phase 1 — MVP : le translator `/inference` (mode local)

- Translator monté via `settrans` sur `/inference`.
- `write` du prompt sur `/inference/prompt` ; extraction des URLs
  (expression rationnelle simple, pas d'interprétation HTML).
- `read` de `/inference/request` (type 1), `/inference/urls`,
  `/inference/task`, `/inference/status`.
- Détection heuristique minimale de la tâche (mots-clés : « résume »,
  « traduis », « réponds »…), surcharge manuelle via `/inference/task`.
- **Livrable** : `inference-translator` compilable sous Hurd, tests
  POSIX (`echo … | tee /inference/prompt && cat /inference/request`).
- **Acceptation** : un prompt contenant une URL produit une requête
  `request` exacte ; `make check` vert.

### Phase 2 — Le client `inference` : IHM minimale

- Bannière colorée, saisie multi-lignes (mode brut `termios`),
  commandes de base (`/editor`, `/task`, `/submit`, `/status`,
  `/quit`).
- Intégration `$EDITOR` : composition du prompt dans nano/vim/emacs,
  relecture du buffer, re-soumission.
- Narration des actions avec le nœud POSIX concerné à chaque étape.
- **Livrable** : client `inference` fonctionnel contre le translator
  de la phase 1.
- **Acceptation** : un utilisateur compose un prompt dans son éditeur,
  le soumet, et voit la requête `request` expliquée puis affichée.

### Phase 3 — Interface riche : couleurs, animations, streaming

- Coloration syntaxique du prompt (URLs, markdown léger) et des
  sorties JSON (clés, chaînes, nombres) ; états des instances et
  statuts HTTP colorés en données, pas en erreurs.
- Animations : spinner pendant l'attente du `result`, effet machine
  à écrire sur la sortie, réaffichage propre.
- Lecture incrémentale de `status` (type 2) puis du `result`
  (type 3) dès leur production par l'agrégateur.
- **Mode cluster dès cette phase** : le client `inference` peut
  piloter une pile **distante** — le trio JSON transite par un
  canal SSH minimal vers l'orchestrateur d'un cluster Hurd
  (2 à 5 nœuds) ; le mode distant complet (serveur `inference`
  par session SSH, registre des clés nominatives révocables)
  reste approfondi en phase 5.
- **Livrable** : IHM complète contre un orchestrateur simulé par
  fichiers de test, y compris à travers le canal SSH du cluster
  (simulé en boucle locale).
- **Acceptation** : démonstration visuelle sans scintillement
  (réaffichage atomique), respect de `NO_COLOR` et des redirections
  non-TTY (pas d'ANSI vers un tube).

### Phase 4 — Intégration de bout en bout avec l'orchestrateur

- Scénario complet : prompt (éditeur) → `request` → orchestrateur
  (httpfs, N neuron-translator) → `result` agrégé affiché en
  streaming dans l'IHM.
- Affichage du `status` (instances démarrées, états, scores) comme
  données de progression.
- **Livrable** : démonstration de bout en bout sur Debian GNU/Hurd.
- **Acceptation** : le même prompt fonctionne via l'IHM et via
  `tee`/`cat` purs ; dépend des phases 1–3 d'
  `orchestrator-translator`.

### Phase 5 — Mode distant : SSH, datacenter et cluster local

- Processus `inference-serveur` lancé par session SSH
  (`ssh utilisateur@hôte inference-serveur`), parlant le protocole
  à trames sur stdio et reliant `/inference` et `/orchestrate`
  locaux au cluster ; aucun port d'écoute dédié.
- Registre des clés publiques SSH nominatives dans PostgreSQL via
  `data-base-translator` ; enregistrement, génération de
  `authorized_keys` depuis le registre, **révocation côté serveur**,
  journal des tentatives SSH refusées.
- Côté client : `inference --remote utilisateur@hôte`
  (authentification SSH standard : agent ou clé de l'utilisateur) ;
  sans cette option, comportement local inchangé.
- **Livrable** : une pile GNU AI complète exécutée sur un cluster
  local (plusieurs machines ou conteneurs), IHM sur le poste
  utilisateur.
- **Acceptation** : le même prompt donne le même résultat en mode
  local et distant, sans rien changer au client sauf `--remote` ;
  la révocation d'une clé bloque son utilisateur sans affecter les
  autres ; le serveur n'écoute sur aucun port autre que sshd.

### Phase 6 — Historique et ergonomie de session

- Historique des prompts de la session (navigation, ré-édition dans
  `$EDITOR`, re-soumission).
- Commandes `history`, `replay` côté client, cohérentes avec les
  commandes `replay`/`history` de `/orchestrate` (phase 4 de
  l'orchestrateur) — sans dupliquer la persistance, qui reste dans
  PostgreSQL via `data-base-translator` ; l'interface ne garde que
  l'état de session volatile.
- **Livrable** : session interactive complète multi-requêtes.
- **Acceptation** : rejouer une requête précédente depuis l'IHM
  n'émet qu'un `write` sur `/inference/prompt` (ou une trame
  `request` en mode distant).

### Phase 7 — Durcissement, tests, CI

- Tests déterministes du translator (suites POSIX sans terminal),
  tests du client via pseudo-terminaux.
- Tests du mode distant : sshd de test sur boucle locale, clé
  refusée, révocation à chaud, coupure de session en cours
  d'exécution.
- CI sous QEMU GNU/Hurd, pilotée par le sandbox
  [gnu-ai/mistral-vm-debian-hurd](https://github.com/gnu-ai/mistral-vm-debian-hurd).
- Documentation utilisateur (`docs/interface.md`, `docs/remote.md`)
  et architecture (`docs/architecture.md`).
- **Livrable** : version 1.0.

### Phase 8 — Session distante de production (post-v1.0)

- Reconnexion et reprise : une coupure réseau en cours de requête ne
  perd pas la requête — la trame `request` est rejouée et la session
  reprend là où elle en était (l'état persistant reste dans
  PostgreSQL, jamais dans le client ; pas de doublon en base).
- Plusieurs utilisateurs simultanés côté serveur : un
  `inference-serveur` par session SSH (phase 5), sans interférence ;
  le registre de clés sert N utilisateurs nommés à la fois.
- IHM de production : progrès de la requête en cours, état du cluster
  et des instances affiché depuis `/orchestrate`, reprise de session
  après reconnexion.
- **Livrable** : client distant de production, version 1.1.
- **Acceptation** : coupure + reconnexion → même résultat, requête non
  dupliquée en base ; 2+ utilisateurs simultanés, résultats identiques
  à l'exécution isolée ; aucun port ouvert hors sshd.

### Phase 9 — Prompt `>` ancré dans `/db` : la réponse du LLM imposée par les données d'entraînement

- **Extension versionnée du contrat** (le trio de la section 3.3 reste
  valide ; les champs ajoutés sont optionnels et annoncés par
  `/inference/version`) :
  - type 1 `request` : `params.grounded` (booléen) et
    `params.context` (tableau d'extraits
    `{ "source_url": …, "checksum": …, "excerpt": … }`, borné par
    `params.max_excerpts`) ; la tâche passe à `answer` ;
  - type 3 `result` : `sources` (tableau `{ "source_url", "checksum" }`
    cités par l'agrégation) et `grounded` (`true` | `false` | `"empty"`
    quand aucun extrait de `/db` ne correspond — jamais
    d'hallucination silencieuse).
- **Côté client** : au prompt `>`, un prompt préfixé par `?` (ex.
  `? quelle est la procédure de sauvegarde`) ou la commande
  `/grounded [question]` déclenche l'ancrage : recherche par mots-clés
  dans `/db/training_data` (lecture POSIX paginée, dédup par checksum),
  écriture de `/inference/params` (`grounded` + `context`), puis
  soumission classique ; narration `→ search /db/training_data …` puis
  `→ write /inference/params`. Sans préfixe, le prompt `>` reste libre.
- **Équivalent POSIX pur** :
  `echo '{"grounded": true}' | tee /inference/params` puis
  `echo "…" | tee /inference/prompt` puis `cat /inference/request`.
- **Réponse produite par le neurone** : la réponse n'est pas une chaîne
  retrouvée dans `/db`, elle est **calculée par `neuron-translator`**
  sur le matériau d'ancrage — exactement comme le fait déjà
  `/entrainement` (`collect_neurons` sur `/llm1…N`,
  `inf_text_to_vector`, `write input`, lecture de la section `Output:`
  via `inf_parse_neuron_output`) : le prompt `?` et les extraits
  retenus de `/db` sont vectorisés (même `inf_text_to_vector` que
  `/entrainement`), écrits dans `input` de chaque `/llm1…N`, et la
  sortie lue du neurone constitue la réponse ; les enregistrements
  `/entrainement` (champ `output` de `training_data`) servent de
  référence. La paire {prompt, context, sortie} produite est
  réenregistrée dans `/db` (`training_data`) — la boucle
  d'apprentissage se ferme.
- **Côté orchestrateur** (fil des phases 3 et 5) : `params.context`
  est distribué aux N instances `/llm1…N` — l'entrée de chaque neurone
  est le prompt **plus** les extraits de `/db` vectorisés ;
  l'agrégateur (vote majoritaire / moyenne, phase 1) combine les
  sorties des neurones et exige les citations `sources` quand
  `grounded` est vrai.
- **Livrable** : contrat gelé (mise à jour de `SPEC.md`), client,
  translator et orchestrateur implémentés, tests POSIX
  (`make check` vert).
- **Acceptation** : avec un corpus connu chargé par
  `/learn`/`/entrainement` (donc présent dans `/db/training_data`), un
  prompt `? …` produit une réponse du LLM fondée uniquement sur ces
  données, avec `sources` citant `source_url` + checksum vérifiables
  (`cat /db/training_data/<id>`) ; sans correspondance, le résultat
  porte `grounded: "empty"` ; démo sur Debian GNU/Hurd (QEMU).
- **Dépend de** : data-base phase 3 (`training_data` servie en lecture
  paginée) et orchestrator phases 3–5.

### Phase 10 — `/db` source de vérité pour `/reply` et la recherche

- `/reply [question]` interroge directement `/db` (recherche par
  mots-clés servie par `data-base-translator`, lecture paginée de
  `/db/training_data`) au lieu du seul cache local NDJSON ; la réponse
  est la **sortie du neurone** — champ `output` des enregistrements
  `/entrainement`, ou ré-exécution de `/llm1…N` sur les extraits
  retrouvés (`inf_text_to_vector` → `write input` → lecture `Output:`)
  ; ce cache, rempli par `/learn`, `/learn-code`, `/entrainement` et
  `/hf sync`, n'est plus qu'un **miroir en lecture** de
  `training_data`.
- `/db search MOT…` sert la base elle-même ; `/db list [N]` et
  `/db count` lisent `/db` directement.
- **Livrable** : client réaligné, `SPEC.md` et page de manuel mis à
  jour.
- **Acceptation** : cache local vidé
  (`rm "$HOME/.inference-training.ndjson"`), `/reply` répond toujours
  depuis `/db` ; chaque réponse citée est relisible en POSIX pur via
  `/db/training_data/<id>`.
- **Dépend de** : phase 9 + data-base phase 7 (lectures paginées
  bornées de `training_data`).

### Phase 11 — Fidélité, métriques de grounding et boucle de mesure

- Métriques persistées via `/db` et exposées dans `/db/status` :
  taux de réponses `grounded: true` avec `sources` résolubles
  (checksum vérifié côté `data-base-translator`), taux
  `grounded: "empty"`, latence de la recherche, nombre d'extraits
  injectés.
- L'évaluateur de l'orchestrateur (phase 5, puis phase 7) pénalise
  les sorties d'instances non ancrées quand `grounded` est vrai et
  pondère l'agrégation en conséquence.
- **Livrable** : métriques dans `/db/status`, politique de pénalité
  dans l'agrégation, documentation.
- **Acceptation** : sur un jeu étiqueté, la réponse ancrée bat la
  réponse libre en fidélité mesurée (citations résolubles) ; toutes
  les métriques sont lisibles en POSIX pur (`cat /db/status`).
- **Dépend de** : phases 9–10 + orchestrator phase 5.
- Le composant d'entraînement manquant est livré :
  `scripts/train-from-db.py` lit `training_data` depuis `/db` (psql,
  repli cache NDJSON), découpe les conversations en paires
  question→réponse, entraîne le MLP sigmoïde (même forward et même
  init déterministe que `neuron-translator`) par backprop, et émet un
  `.nn` v2 chargeable (`echo 'load /tmp/model.nn' | tee /llm1`) — la
  boucle se ferme : `/db` → `.nn` → `/llm1…N` → `/reply`.

### Phase 12 — Réponses façon LLM même sans cluster (délivrée, hors-ligne)

- Hors cluster (aucun `/llm<N>` monté), `/reply` ne dump plus
  l'enregistrement brut tronqué à 2000 caractères :
  `inf_training_answer` (`src/training.c`) compose une réponse courte
  et ancrée — les meilleures phrases (score IDF des mots de la
  question) des enregistrements NDJSON correspondants, ou une fenêtre
  d'environ 240 caractères autour du premier mot-clé pour les
  transcripts sans ponctuation — citée avec le `source_url` du record.
- Le chemin neurone (`/llm1…N` via l'orchestrateur, phases 9–10) reste
  la réponse LLM « pleine » ; cette phase est le palier hors-ligne,
  livrée en attendant.
- **Livrable** : `inf_training_answer` + 8 tests de contrat
  (`test_contract` 44/44 OK), CHANGELOG à jour.
- **Acceptation** : `make check` vert ; en `--batch` sur un cache NDJSON
  connu, `/reply <question>` renvoie `réponse (ancrée sur <url>) :
  <phrase courte>` et jamais le dump brut.
- **Dépend de** : rien (fonctionne hors-ligne) ; remplacé à terme par
  les phases 9–10 quand `/db` + `/llm1…N` sont servis.

---

## 6. Contraintes et conventions techniques

- **Langue du code et des commentaires** : anglais, style Claude
  Delannoy (commentaires abondants), en cohérence avec
  `neuron-translator` et `orchestrator-translator`.
- **C23 / POSIX.1-2008**, bibliothèques Hurd (`trivfs` pour le MVP,
  `netfs` pour l'arborescence complète de la section 3.4).
- **Zéro allocation dans les chemins chauds** : les chemins d'affichage
  réutilisent des buffers pré-alloués, cohérent avec les choix de
  performance de la pile.
- **Multitâche et multi-utilisateurs** : le translator doit accepter
  plusieurs utilisateurs **simultanément** — un prompt, une
  requête et une session par utilisateur, sans interférence entre
  elles ; aucun état global non protégé ne doit sérialiser les
  utilisateurs ; en mode distant, un serveur `inference` par
  session SSH (section 3.5) porte cette exigence, le registre des
  clés de `/db` servant plusieurs utilisateurs nommés à la fois.
- **Pas de dépendance TUI** : ANSI + `termios` uniquement ; `NO_COLOR`
  et les sorties non-TTY désactivent tout décor.
- **Zéro bibliothèque de chiffrement** : le mode distant invoque le
  binaire `ssh` (OpenSSH) et délègue tout le transport sécurisé ;
  le mode local et le translator seul n'ont aucune dépendance
  réseau.
- **Interface muette côté translator, narration côté client** :
  `/inference` n'expose que des données interprétables.
- **Erreurs réseau ≠ erreurs POSIX** : un statut HTTP non-200 vu dans
  un résultat est une donnée affichée en couleur d'information
  (philosophie `httpfs`), jamais une erreur de l'interface.
- **Clés SSH : standard OpenSSH** ; la partie privée ne quitte jamais
  la machine de l'utilisateur, seules les clés publiques sont
  enregistrées dans le registre PostgreSQL.
- Chaque translator reste remplaçable : l'interface ne connaît que
  les points de montage et les contrats, jamais les binaires de la
  pile.

### Stratégie de tests unitaires

- **Harnais maison minimal** : macros `CHECK` et compteurs en
  C23/POSIX, zéro framework externe — même convention que
  `tests/test_neuron.c` (`neuron-translator`) et la suite
  d'`httpfs-translator` ; `make check` est la cible standard, exigée
  par les critères d'acceptation.
- **Le noyau d'extraction d'abord** : détection d'URLs, détection de
  tâche, extraction de paramètres — pur POSIX, sans terminal,
  testable sur toute machine comme le noyau de neuron ; les tests
  dérivent du contrat gelé (le JSON de la section 3.3), jamais de
  l'implémentation.
- **Le contrat POSIX est le premier test** :
  `echo … | tee /inference/prompt && cat /inference/request` fait
  partie de la suite, exécuté sur le translator réellement monté.
- **Client sans décor parasite** : tests via pseudo-terminaux ; en
  sortie non-TTY (tube ou fichier), aucun code ANSI ne doit fuir,
  `NO_COLOR` est respecté.
- **Mode distant isolé** : sshd de test sur boucle locale (clé
  refusée, révocation à chaud, coupure de session) — jamais un
  réseau réel dans la suite.

---

## 7. Jalons synthétiques

| Phase | Contenu | Dépend de |
|---|---|---|
| 0 | Spécification, trio JSON, arborescence, mode distant SSH, clés | — |
| 1 | MVP translator : prompt → `request` (mode local) | 0 |
| 2 | Client `inference` : saisie, `$EDITOR`, narration | 1 |
| 3 | Couleurs, animations, coloration, streaming | 2 |
| 4 | Bout en bout avec `orchestrator-translator` | 1–3, orchestrateur 1–3 |
| 5 | Mode distant : SSH, serveur par session, clés révocables, cluster | 0, 4 |
| 6 | Historique, `replay`, sessions | 2–4 |
| 7 | Durcissement, CI Hurd, v1.0 | 1–6 |
| 8 | Production distante : reconnexion/reprise, multi-utilisateurs, v1.1 | 5, 7 | orchestrateur phase 7 |
| 9 | Prompt `>` ancré dans `/db` : grounding, citations, `grounded:"empty"` | 0, 3 | data-base 3, orchestrateur 3–5 |
| 10 | `/reply` et recherche servis par `/db` (source de vérité) | 9 | data-base 7 |
| 11 | Fidélité, métriques de grounding, pénalité de l'évaluateur | 9–10 | orchestrateur 5 |

La phase 1 de ce dépôt est un prérequis direct de la phase 3 de
`orchestrator-translator` (acquisition réseau) : les deux fils de
travail se synchronisent sur le contrat `/inference/request` gelé
en phase 0. La phase 5 (mode distant) dépend du registre de clés
SSH chez `data-base-translator` et n'invalide aucun contrat local :
le trio JSON `request`/`status`/`result` reste l'invariant des deux
modes, seul le transport diffère (fichiers locaux ou canal SSH).
