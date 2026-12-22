#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
"""Boot the whole GNU AI translator stack on GNU/Hurd, then drop into
the interactive `inference` client.

Run as root inside the VM (e.g. over `ssh -p 2222 root@127.0.0.1`):

    python3 /root/launch_inference.py                 # full stack
    python3 /root/launch_inference.py inbox "idée"   # commande workflow GTD
    python3 /root/launch_inference.py /help           # aide workflow
    python3 /root/launch_inference.py --no-db --no-web
    python3 /root/launch_inference.py --train --epochs 50   # + initial E2 training
    python3 /root/launch_inference.py --dry-run       # print the plan only

The project checkouts are expected under --src-root (default /root):

    inference-translator/  orchestrator-translator/  data-base-translator/
    neuron-translator/     httpfs-translator/

(clone them in the guest, or inject pre-built tarballs with
inject-src.sh from mistral-vm-debian-hurd).  Each tree is built with
autoreconf/configure/make when its binary is missing.

Mounts, in dependency order (stale mounts are dropped first):

    /db           db-translator --conninfo "dbname=gnuai"
                  (the PostgreSQL cluster is started and the role/db are
                   created when pg_ctlcluster is present; without
                   PostgreSQL, /orchestrate falls back to --storage mem)
    /orchestrate  orchestrator-translator --storage db:/db
                   --instances node:/llm --neuron <sigmoid-neuron-translator>
                  (the scheduler mounts the /llm<N> nodes itself)
    /inference    inference-translator
    /web          httpfs <URL>            (skipped with --no-web)

Then execs: inference --mount /inference --db /db --orchestrate
/orchestrate   (the phase-2 interactive client: /submit, /entrainement,
/status, /quit).  With --train, an initial /entrainement --train run
(phase E2: the external trainer learns from /db and the resulting .nn
is loaded on /llm1 and versioned in the models table) is executed in
batch mode before the interactive session.  If the client binary is
unavailable, a minimal Python REPL over the /inference nodes is used
instead.
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import textwrap
import time
import urllib.request
from datetime import datetime, timezone
from html.parser import HTMLParser
from pathlib import Path

# readline: persistent command history for the REPL (↑/↓ recall, Ctrl-R search)
try:
    import readline
    HISTFILE = os.path.expanduser("~/.gnuai_inference_history")
    try:
        readline.read_history_file(HISTFILE)
    except (FileNotFoundError, OSError):
        pass
    readline.set_history_length(1000)
    import atexit
    atexit.register(lambda: readline.write_history_file(HISTFILE))
except ImportError:
    readline = None  # non-interactive (Hurd serial console, pipes)


DRY = False

# ---------------------------------------------------------------------
# Workspace ontologique personnel (commandes GTD), embarquées pour que
# ce script reste autonome dans la VM.  Mêmes commandes que le
# launch_inference.py du host : init note list branche db url auto
# install-cron inbox projet casquette help.
# ---------------------------------------------------------------------

WORKSPACE = Path.home() / "workspace"
DB_DIR = Path.home() / "db"
DB_FILE = DB_DIR / "workspace.json"

ONTOLOGIE = {
    "nom": "Workspace ontologique personnel",
    "version": "1.1",
    "branches": {
        "inbox": {"description": "Boîte de réception GTD.", "sous-branches": []},
        "projets": {"description": "Gestion des projets.",
                    "sous-branches": ["en-cours", "termines", "idees"]},
        "casquettes": {"description": "Rôles / casquettes.", "sous-branches": []},
        "developpement-personnel": {
            "description": "Développement personnel.",
            "sous-branches": ["habitudes", "apprentissages", "bien-etre"]},
        "contexte": {"description": "Notes de contexte du LLM.",
                     "sous-branches": []},
    },
}

WORKFLOW_CMDS = {"init", "note", "list", "branche", "db", "url", "auto",
                 "install-cron", "inbox", "projet", "casquette",
                 "help", "/help"}


def db_load():
    if DB_FILE.exists():
        return json.loads(DB_FILE.read_text(encoding="utf-8"))
    return {}


def db_save(data):
    DB_DIR.mkdir(parents=True, exist_ok=True)
    DB_FILE.write_text(json.dumps(data, indent=2, ensure_ascii=False),
                       encoding="utf-8")


def wf_init():
    for branche, spec in ONTOLOGIE["branches"].items():
        (WORKSPACE / branche).mkdir(parents=True, exist_ok=True)
        for sous in spec["sous-branches"]:
            (WORKSPACE / branche / sous).mkdir(parents=True, exist_ok=True)
    data = dict(ONTOLOGIE)
    data["cree_le"] = datetime.now(timezone.utc).isoformat()
    (WORKSPACE / "ontologie.json").write_text(
        json.dumps(data, indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"Workspace initialisé : {WORKSPACE}")


def wf_note(branche, titre, contenu):
    if branche not in ONTOLOGIE["branches"]:
        sys.exit(f"Branche inconnue : {branche!r}")
    d = WORKSPACE / branche
    d.mkdir(parents=True, exist_ok=True)
    ts = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S")
    p = d / f"{ts}_{titre.lower().replace(' ', '_')}.md"
    p.write_text(f"# {titre}\n\n- branche : {branche}\n- date : {ts}\n\n"
                 f"{contenu}\n", encoding="utf-8")
    print(f"Note enregistrée : {p}")


def wf_list():
    d = WORKSPACE / "contexte"
    notes = sorted(d.glob("*.md")) if d.exists() else []
    print(f"Notes de contexte ({len(notes)}) :")
    for n in notes:
        print(f"  - {n.name}")


def _slug(nom):
    return re.sub(r"[^a-z0-9]+", "-", nom.lower()).strip("-") or "sans-nom"


def wf_branche(nom, parent="casquettes"):
    if parent not in ONTOLOGIE["branches"]:
        sys.exit(f"Branche parente inconnue : {parent!r}")
    p = WORKSPACE / parent / _slug(nom)
    p.mkdir(parents=True, exist_ok=True)
    print(f"Sous-branche créée : {p}")


def db_write(branche, titre, contenu):
    if branche not in ONTOLOGIE["branches"]:
        sys.exit(f"Branche inconnue : {branche!r}")
    data = db_load()
    cle = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S")
    data.setdefault(branche, {})[cle] = {"titre": titre, "contenu": contenu}
    db_save(data)
    print(f"Écrit dans {DB_FILE} : [{branche}] {cle} = {titre!r}")


def db_read(branche=None):
    data = db_load()
    if branche:
        for cle, e in sorted(data.get(branche, {}).items()):
            if not isinstance(e, dict):
                print(f"  {cle} — (entrée non structurée, ignorée)")
                continue
            print(f"  {cle} — {e.get('titre', '?')}\n    {e.get('contenu', '')}")
    else:
        for b, entrees in data.items():
            print(f"[{b}] {len(entrees)} entrée(s)")


class _TextExtractor(HTMLParser):
    def __init__(self):
        super().__init__()
        self._parts = []
        self._skip = 0

    def handle_starttag(self, tag, attrs):
        if tag in ("script", "style"):
            self._skip += 1

    def handle_endtag(self, tag):
        if tag in ("script", "style") and self._skip > 0:
            self._skip -= 1

    def handle_data(self, data):
        if self._skip == 0:
            self._parts.append(data)

    def texte(self):
        return re.sub(r"\s+", " ", " ".join(self._parts)).strip()


def fetch_url(url, max_chars=20000):
    req = urllib.request.Request(
        url, headers={"User-Agent": "launch_inference/1.0 (+hurd-vm)"})
    with urllib.request.urlopen(req, timeout=30) as r:
        raw = r.read().decode("utf-8", errors="replace")
    if raw.lstrip()[:15].lower().startswith("<!doctype") or \
            "<html" in raw.lower()[:500]:
        ex = _TextExtractor()
        ex.feed(raw)
        texte = ex.texte()
    else:
        texte = raw
    return texte[:max_chars]


def wf_url(url, branche="contexte"):
    if branche not in ONTOLOGIE["branches"]:
        sys.exit(f"Branche inconnue : {branche!r}")
    try:
        contenu = fetch_url(url)
    except Exception as e:
        sys.exit(f"Échec du chargement de {url} : {e}")
    data = db_load()
    cle = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S")
    data.setdefault(branche, {})[cle] = {"titre": url, "type": "url",
                                         "url": url, "contenu": contenu}
    db_save(data)
    wf_note(branche, f"source_{cle}", f"Source : {url}\n\n{contenu[:2000]}")
    print(f"URL chargée dans {DB_FILE} : {url} ({len(contenu)} caractères)")


def wf_auto():
    f = DB_DIR / "urls.txt"
    if not f.exists():
        sys.exit(f"Fichier d'URL introuvable : {f}")
    ok = ko = 0
    for ligne in f.read_text(encoding="utf-8").splitlines():
        ligne = ligne.strip()
        if not ligne or ligne.startswith("#"):
            continue
        url, _, branche = ligne.partition("|")
        try:
            wf_url(url.strip(), branche.strip() or "contexte")
            ok += 1
        except SystemExit as e:
            print(f"  échec : {e}")
            ko += 1
    print(f"Auto-ingestion terminée : {ok} URL chargées, {ko} échec(s).")


def wf_inbox(texte):
    if texte is None:
        d = WORKSPACE / "inbox"
        items = sorted(d.glob("*.md")) if d.exists() else []
        print(f"Boîte de réception ({len(items)} élément(s) à traiter) :")
        for i in items:
            print(f"  - {i.name}")
        return
    ts = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%f")
    p = WORKSPACE / "inbox" / f"{ts}.md"
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(f"# {texte}\n\n- capturé le : {ts}\n- statut : à traiter\n",
                 encoding="utf-8")
    data = db_load()
    data.setdefault("inbox", {})[ts] = {"titre": texte, "contenu": ""}
    db_save(data)
    print(f"Capturé dans l'inbox : {p}")


def wf_projet(nom, desc):
    d = WORKSPACE / "projets" / _slug(nom)
    d.mkdir(parents=True, exist_ok=True)
    (d / "README.md").write_text(
        f"# Projet : {nom}\n\n## Résultat attendu\n{desc}\n\n"
        "## Prochaine action\n- \n\n## Notes\n- \n", encoding="utf-8")
    data = db_load()
    cle = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S")
    data.setdefault("projets", {})[cle] = {"titre": nom, "contenu": desc,
                                           "dossier": str(d)}
    db_save(data)
    print(f"Projet créé : {d}")


def wf_casquette(nom, desc):
    d = WORKSPACE / "casquettes" / _slug(nom)
    d.mkdir(parents=True, exist_ok=True)
    (d / "README.md").write_text(
        f"# Casquette : {nom}\n\n## Responsabilités\n{desc}\n\n## Notes\n- \n",
        encoding="utf-8")
    data = db_load()
    cle = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S")
    data.setdefault("casquettes", {})[cle] = {"titre": nom, "contenu": desc,
                                              "dossier": str(d)}
    db_save(data)
    print(f"Casquette créée : {d}")


def wf_install_cron(freq="0 * * * *"):
    script = os.path.abspath(__file__)
    ligne = (f"{freq} cd {Path.home()} && python3 {script} auto "
             f">> {DB_DIR}/auto.log 2>&1")
    try:
        cur = subprocess.run(["crontab", "-l"], capture_output=True,
                             text=True).stdout
    except FileNotFoundError:
        sys.exit("crontab n'est pas disponible.")
    if "launch_inference.py auto" in cur:
        print("La tâche cron est déjà installée.")
        return
    subprocess.run(["crontab", "-"], input=cur + ligne + "\n", text=True,
                   check=True)
    print(f"Tâche cron installée : {ligne}")


WORKFLOW_HELP = """
Commandes workflow (workspace ontologique, ~/workspace + ~/db) :
    init | note <branche> <titre> <contenu...> | list | branche <nom> [parent]
    db put <branche> <titre> <contenu...> | db get [branche]
    url <url> [branche] | auto | install-cron [cron]
    inbox <texte...> | inbox list | projet <nom> <desc...> | casquette <nom> <desc...>
Sans commande : boot la pile GNU AI (comportement historique).
"""


def run_workflow(cmd, args):
    """Dispatch one workflow command; returns a process exit code."""
    if cmd in ("help", "/help"):
        print(__doc__.splitlines()[0])
        print(WORKFLOW_HELP)
        return 0
    if cmd == "init":
        wf_init()
    elif cmd == "note" and len(args) >= 3:
        wf_note(args[0], args[1], " ".join(args[2:]))
    elif cmd == "list":
        wf_list()
    elif cmd == "branche" and args:
        wf_branche(args[0], args[1] if len(args) > 1 else "casquettes")
    elif cmd == "db" and len(args) >= 2 and args[0] == "put":
        db_write(args[1], args[2], " ".join(args[3:]))
    elif cmd == "db" and args and args[0] == "get":
        db_read(args[1] if len(args) > 1 else None)
    elif cmd == "url" and args:
        wf_url(args[0], args[1] if len(args) > 1 else "contexte")
    elif cmd == "auto":
        wf_auto()
    elif cmd == "install-cron":
        wf_install_cron(args[0] if args else "0 * * * *")
    elif cmd == "inbox":
        wf_inbox(" ".join(args) if args and args[0] != "list" else None)
    elif cmd == "projet" and len(args) >= 2:
        wf_projet(args[0], " ".join(args[1:]))
    elif cmd == "casquette" and len(args) >= 2:
        wf_casquette(args[0], " ".join(args[1:]))
    else:
        print(WORKFLOW_HELP)
        return 2
    return 0


def run(cmd, cwd=None, check=True):
    print("+ " + " ".join(cmd) + (f"   (in {cwd})" if cwd else ""))
    if DRY:
        return subprocess.CompletedProcess(cmd, 0)
    return subprocess.run(cmd, cwd=cwd, check=check)


def build_tree(src_root, name, binary_rel, dry_run):
    """Return the absolute path of the tree's binary, building the
    tree first when the binary is missing or not executable (e.g. a
    stale host-built binary synced into the guest)."""
    tree = os.path.join(src_root, name)
    binary = os.path.join(tree, binary_rel)
    def usable():
        if not os.path.exists(binary):
            return False
        if os.access(binary, os.X_OK):
            r = subprocess.run([binary, "--version"], capture_output=True)
            return r.returncode == 0 or b"cannot execute" not in r.stderr
        return False
    if dry_run or usable():
        return binary
    if not os.path.isdir(tree):
        sys.exit(f"missing checkout: {tree} (clone it or inject a tarball)")
    if not os.path.exists(os.path.join(tree, "configure")):
        run(["autoreconf", "-i"], cwd=tree)
    run(["./configure"], cwd=tree)
    run(["make"], cwd=tree)
    if not os.path.exists(binary):
        sys.exit(f"the build of {tree} produced no {binary_rel}")
    return binary


def drop(mount_point, dry_run):
    if not dry_run:
        subprocess.run(["settrans", "-g", mount_point], capture_output=True)


def mount(mount_point, prep, cmd, dry_run, settle=0):
    drop(mount_point, dry_run)
    if not dry_run:
        prep(mount_point)
    run(["settrans", "-a", mount_point] + cmd, check=not dry_run)
    if settle and not dry_run:
        time.sleep(settle)


def prep_dir(mp):
    # If a previous translator left a file node here, remove it first
    if os.path.exists(mp) and not os.path.isdir(mp):
        os.unlink(mp)
    os.makedirs(mp, exist_ok=True)


def prep_node(mp):
    subprocess.run(["rm", "-rf", mp], capture_output=True)
    open(mp, "w").close()


def setup_postgres(dry_run):
    """Start the local cluster and create the role/db that db-translator
    connects to (same recipe as orchestrator-translator/ci/guest-hurd.sh:
    Hurd has no reliable peer credentials, so local connections are
    trusted).  Returns True when `psql -d gnuai` works as root."""
    if shutil.which("pg_ctlcluster") is None or shutil.which("psql") is None:
        return False
    if dry_run:
        return True
    versions = sorted(os.listdir("/etc/postgresql")) \
        if os.path.isdir("/etc/postgresql") else []
    if not versions:
        return False
    ver = versions[-1]
    run(["pg_ctlcluster", ver, "main", "start"], check=False)
    hba = f"/etc/postgresql/{ver}/main/pg_hba.conf"
    with open(hba, "w") as f:
        f.write("local   all   all                 trust\n"
                "host    all   all   127.0.0.1/32  trust\n"
                "host    all   all   ::1/128       trust\n")
    run(["pg_ctlcluster", ver, "main", "restart"], check=False)
    # Non-destructive: create the role/db only when missing — never
    # drop an existing gnuai (it holds training_data and models).
    r = subprocess.run(["psql", "-U", "postgres", "-tAc",
                        "select 1 from pg_roles where rolname='root'"],
                       capture_output=True, text=True)
    if r.returncode == 0 and r.stdout.strip() != "1":
        run(["psql", "-U", "postgres", "-tAc",
             "create role root login superuser"], check=False)
    r = subprocess.run(["psql", "-U", "postgres", "-tAc",
                        "select 1 from pg_database where datname='gnuai'"],
                       capture_output=True, text=True)
    if r.returncode == 0 and r.stdout.strip() != "1":
        run(["createdb", "-U", "postgres", "-O", "root", "gnuai"],
            check=False)
    r = subprocess.run(["psql", "-d", "gnuai", "-tAc", "select current_user"],
                       capture_output=True, text=True)
    ok = r.returncode == 0 and r.stdout.strip() == "root"
    print(f"[{'ok' if ok else 'warn'}] PostgreSQL gnuai as root: "
          f"{r.stdout.strip() or r.stderr.strip()[:200]}")
    return ok


def reindent_code(src):
    """Normalize code indentation: +4 after ':', dedent on return/break/etc."""
    out = []
    indent = 0
    for line in src.split("\n"):
        stripped = line.lstrip(" \t")
        if stripped.startswith(("return", "break", "continue", "pass", "raise")):
            kw = stripped.split()[0]
            if len(stripped) == len(kw) or stripped[len(kw)] in " \t":
                indent = max(0, indent - 1)
        out.append("    " * indent + stripped)
        if stripped.endswith(":"):
            indent += 1
    return "\n".join(out)


def looks_like_code(text):
    return any(k in text for k in ("def ", "import ", "class ", "```"))


def db_search_answer(query, conninfo="dbname=gnuai host=127.0.0.1 user=gnuai password=gnuai", top=3):
    """Search training_data in PostgreSQL for the best matching records.
    Scoring: word overlap (IDF-like) + boost for code content (def, ```,
    import, class) when the query mentions code/python/fonction.  Returns
    the gpt: answer part of the best record."""
    import subprocess as sp
    qlower = query.lower()
    qwords = set(w.lower().strip(".,;:!?()[]{}'\"") for w in query.split() if len(w) > 2)
    if not qwords:
        return None
    wants_code = any(k in qlower for k in ("code", "python", "fonction", "function", "script", "programme", "def ", "class "))
    r = sp.run(["psql", conninfo, "-tA", "-F", "\t", "-c",
                "SELECT source_url, left(content, 4000) FROM training_data "
                "ORDER BY id DESC LIMIT 300"],
               capture_output=True, text=True)
    if r.returncode != 0:
        return None
    # Rejoin multi-line records: a line starting with a URL begins a new record
    records = []
    for line in r.stdout.splitlines():
        if line.startswith(("hf://", "http://", "https://")) and "\t" in line:
            url, content = line.split("\t", 1)
            records.append([url, content])
        elif records:
            records[-1][1] += "\n" + line
    best = []
    for url, content in records:
        clower = content.lower()
        cwords = set(w.lower().strip(".,;:!?()[]{}'\"") for w in content.split())
        score = len(qwords & cwords)
        if score == 0:
            continue
        # Boost code records when the query asks for code
        if wants_code and any(k in clower for k in ("def ", "```", "import ", "class ", "return ")):
            score += 5
        # Boost records naming the SAME error class as the query
        # (SyntaxError, IndentationError, ...) — a generic code text must
        # not outrank a record that actually addresses the error.
        for w in qwords:
            if (w.endswith("error") or w.endswith("exception")) and len(w) >= 5 and w in cwords:
                score += 8
        # Prefer records that have a gpt: answer
        if "\ngpt:" in clower:
            score += 2
        best.append((score, url, content))
    if not best:
        return None
    # Garde « signature d'erreur » : si la requête nomme une classe d'erreur
    # (SyntaxError, ...), un record qui ne la mentionne ni ne partage
    # plusieurs mots du message ne doit pas gagner (réponse hors sujet).
    err_classes = [w for w in qwords
                   if (w.endswith("error") or w.endswith("exception"))
                   and len(w) >= 5]
    if err_classes:
        best.sort(key=lambda x: -x[0])
        _, url, content = best[0]
        clower = content.lower()
        cwords = set(w.lower().strip(".,;:!?()[]{}'\"") for w in content.split())
        if not any(c in cwords for c in err_classes):
            return None
        return {"source": url, "score": best[0][0], "answer": content}
    best.sort(key=lambda x: -x[0])
    # Extract the answer: after the LAST "gpt:" marker
    _, url, content = best[0]
    low = content.lower()
    idx = low.rfind("\ngpt:")
    if idx >= 0:
        ans = content[idx + 5:].strip()
    elif "gpt:" in low:
        ans = content[low.index("gpt:") + 4:].strip()
    elif "\n---\n" in content:
        ans = content.split("\n---\n", 1)[1].strip()
    else:
        ans = content.strip()
    # Clean up: if the answer still starts with "human:", take the part after it
    if ans.lower().startswith("human:"):
        ans = ans[6:].strip()
    if looks_like_code(ans):
        ans = reindent_code(ans)
    return {"answer": ans[:800], "source": url, "score": best[0][0],
            "matches": len(best)}


def _reindent_code(code):
    """Réindente un bloc de code : unité normalisée à 4 espaces par niveau
    d'indentation, sans espaces en fin de ligne, lignes vides multiples
    ramenées à une seule.  La structure (niveaux relatifs) est conservée."""
    code = textwrap.dedent(code)
    lines = [l.rstrip() for l in code.splitlines()]
    # Largeurs d'indentation originales STRICTEMENT positives -> 4, 8, 12...
    indents = sorted({len(l) - len(l.lstrip()) for l in lines
                     if l.strip() and len(l) > len(l.lstrip())})
    niveaux = {w: 4 * (i + 1) for i, w in enumerate(indents)}
    out = []
    for l in lines:
        if not l.strip():
            if out and out[-1] == "":
                continue
            out.append("")
            continue
        w = len(l) - len(l.lstrip())
        out.append(" " * niveaux.get(w, 0) + l.strip())
    while out and out[0] == "":
        out.pop(0)
    while out and out[-1] == "":
        out.pop()
    return "\n".join(out)


def format_answer(text):
    """Formate une réponse d'inférence avant affichage.

    Si la réponse ressemble à du code (triple quote ouvrant, ou majorité
    de lignes de code : def/class/import/from/affectation de littéral),
    le bloc est réindenté proprement via _reindent_code().  Sinon le
    texte libre est renvoyé tel quel, simplement débarrassé de ses espaces
    en fin de ligne.  Un JSON (réponse structurée) n'est jamais touché."""
    if text is None:
        return ""
    non_vides = [l for l in text.splitlines() if l.strip()]
    code_like = re.findall(
        r"^(?:def |class |import |from |if __name__|@|\S.* = \{|\S.* = \[)",
        text, re.M)
    mot_cle = ("def ", "class ", "import ", "from ", "if ", "elif ",
               "else:", "for ", "while ", "return ", "try:", "with ",
               "@", "print(", "#")
    looks_code = (text.lstrip().startswith(('"""', "'''"))
                  or (non_vides and non_vides[0].strip().startswith(mot_cle))
                  or (non_vides and len(code_like) >= max(2, len(non_vides) // 2)))
    if looks_code:
        return _reindent_code(text)
    return "\n".join(l.rstrip() for l in text.splitlines())


def print_answer(prefix, text):
    """Affiche une réponse en indentant chaque ligne sous le préfixe."""
    formatted = format_answer(text)
    for l in formatted.splitlines():
        print(prefix + l if l else "")


def repl(mount_point):
    """Minimal fallback client over the /inference nodes.

    Supports /submit (write prompt, poll status, show text answer from
    /db training data) and /reply <question> (probe /llm1..N, send input
    vector, read neuron output + text answer).
    """
    print("inference REPL (fallback): type a prompt (= /reply PROMPT, default), "
          "/submit, /reply QUESTION, /sigmoid, /history, /quit to exit")
    turn = 0
    buf = []            # brouillon multi-lignes, soumis par /submit
    prev = ""           # dernier prompt : chaînage logique et évolutif
    while True:
        try:
            line = input("> ")
        except (EOFError, KeyboardInterrupt):
            print()
            break
        if line.strip() in ("/quit", "/q", "exit", "quit"):
            break
        if not line.strip():
            continue
        # Save to readline history (persisted to HISTFILE on exit)
        if readline is not None and line.strip() not in ("/quit", "/q", "exit", "quit"):
            readline.add_history(line)
        if line.strip() == "/history":
            if readline is not None:
                n = readline.get_current_history_length()
                for i in range(1, n + 1):
                    print(f"  {i:4d}  {readline.get_history_item(i)}")
            else:
                print("  (readline non disponible — historique en mémoire uniquement)")
            continue
        if line.strip() == "/sigmoid":
            # Probe /llm1..16
            found = 0
            for i in range(1, 17):
                node = f"/llm{i}"
                try:
                    with open(node) as f:
                        out = f.read()
                    if "Output:" in out:
                        print(f"  /llm{i}: " + " ".join(
                            l.strip() for l in out.splitlines()
                            if l.strip().startswith("[")))
                        found += 1
                except OSError:
                    pass
            if not found:
                print("  aucun neurone monté (/llm1..N illisibles)")
            continue
        if line.strip() == "/submit" or line.strip().startswith("/submit "):
            # /submit [texte] : écrit le prompt dans <mount>/prompt, lit
            # request + status, puis affiche la réponse ancrée (cache
            # d'entraînement) — comme le client C phase 2.
            arg = line.strip()[7:].strip()
            prompt = arg if arg else "\n".join(buf)
            # chaînage : reprend le prompt précédent
            if prev:
                prompt = prev + "\n" + prompt
            if not prompt.strip():
                print("  rien à soumettre (buffer vide)")
                continue
            with open(os.path.join(mount_point, "prompt"), "w") as f:
                f.write(prompt + "\n")
            before = ""
            try:
                with open(os.path.join(mount_point, "status")) as f:
                    before = f.read().strip()
            except OSError:
                pass
            for _ in range(100):            # poll status ~10 s max
                try:
                    with open(os.path.join(mount_point, "status")) as f:
                        st = f.read().strip()
                    if st and st != before:
                        break
                except OSError:
                    pass
                time.sleep(0.1)
            try:
                with open(os.path.join(mount_point, "request")) as f:
                    req = f.read().strip()
                if req:
                    print(f"  request: {req}")
            except OSError:
                pass
            try:
                with open(os.path.join(mount_point, "status")) as f:
                    print(f"  status: {f.read().strip()}")
            except OSError:
                pass
            ans = db_search_answer(prompt)
            if ans:
                print(f"  💬 réponse (ancrée sur {ans['source']}, score {ans['score']}):")
                print_answer("  ", ans["answer"])
            prev = prompt
            buf.clear()
            continue
        if line.strip().startswith("/reply"):
            query = line.strip()[6:].strip()
            if not query:
                print("  usage: /reply <question>")
                continue
            # Probe /llm1..16, send input vector, read output
            vec = text_to_vector(query, 10)
            incmd = "input " + ",".join(f"{v:.6f}" for v in vec) + "\n"
            llm = None
            for i in range(1, 17):
                node = f"/llm{i}"
                if os.path.exists(node):
                    try:
                        with open(node, "r+") as f:
                            f.write(incmd)
                            f.flush()
                            f.seek(0)
                            out = f.read()
                        if "Output:" in out:
                            llm = node
                            vals = [l.strip() for l in out.splitlines()
                                    if l.strip().startswith("[")]
                            print(f"  neurone {node}: " + " ".join(vals))
                            break
                    except OSError:
                        pass
            if llm is None:
                print("  aucun neurone disponible")
            # Text answer from training data
            ans = db_search_answer(query)
            if ans:
                print(f"  💬 réponse (ancrée sur {ans['source']}, score {ans['score']}, {ans['matches']} correspondances):")
                print_answer("  ", ans["answer"])
            continue
        # Default: /reply semantics — a plain prompt (no /command) is treated
        # as /reply <text>: probe neurons + anchored answer from training data.
        # (P0 feature 2026-12-22: /reply is the default action.)
        query = line.strip()
        if prev:                # chaînage : reprend le prompt précédent
            query = prev + "\n" + query
        prev = query
        buf = [query]           # buffer courant = prompt chaîné, pour /submit
        vec = text_to_vector(query, 10)
        incmd = "input " + ",".join(f"{v:.6f}" for v in vec) + "\n"
        llm = None
        for i in range(1, 17):
            node = f"/llm{i}"
            if os.path.exists(node):
                try:
                    with open(node, "r+") as f:
                        f.write(incmd)
                        f.flush()
                        f.seek(0)
                        out = f.read()
                    if "Output:" in out:
                        llm = node
                        vals = [l.strip() for l in out.splitlines()
                                if l.strip().startswith("[")]
                        print(f"  neurone {node}: " + " ".join(vals))
                        break
                except OSError:
                    pass
        # Anchored text answer from training data (primary output)
        ans = db_search_answer(query)
        if ans:
            print(f"  💬 réponse (ancrée sur {ans['source']}, score {ans['score']}):")
            print_answer("  ", ans["answer"])
        # Also submit to /inference/prompt for the orchestrator path
        with open(os.path.join(mount_point, "prompt"), "w") as f:
            f.write(line + "\n")


def text_to_vector(text, size):
    """Byte histogram of text — same as inf_text_to_vector in neuron.c."""
    vec = [0.0] * size
    for ch in text.encode("utf-8", errors="replace"):
        vec[ch % size] += 1.0
    total = sum(vec) or 1.0
    return [v / total for v in vec]


def main():
    # Workflow GTD commands (with or without leading '/'): run them and
    # exit; anything else boots the translator stack as before.
    if len(sys.argv) > 1 and sys.argv[1].lstrip("/") in WORKFLOW_CMDS:
        return run_workflow(sys.argv[1].lstrip("/"), sys.argv[2:])

    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--src-root", default="/root",
                    help="directory holding the project checkouts "
                         "(default: /root)")
    ap.add_argument("--url", default="https://example.org",
                    help="base URL mounted at /web by httpfs")
    ap.add_argument("--no-db", action="store_true",
                    help="do not mount /db (orchestrator uses --storage mem)")
    ap.add_argument("--no-web", action="store_true",
                    help="do not mount /web")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the plan without executing anything")
    ap.add_argument("--train", action="store_true",
                    help="run /entrainement --train once (phase E2) after "
                         "mounting, so the session starts with a model "
                         "learned from /db instead of random weights")
    ap.add_argument("--epochs", type=int, default=50,
                    help="epochs for the initial --train run (default 50)")
    opts = ap.parse_args()
    global DRY
    DRY = opts.dry_run

    if os.geteuid() != 0 and not opts.dry_run:
        sys.exit("must run as root inside the Hurd VM "
                 "(mounting translators needs root)")
    if shutil.which("settrans") is None and not opts.dry_run:
        sys.exit("settrans not found: this script runs inside the "
                 "GNU/Hurd guest, not on the host")

    src = opts.src_root
    inf_bin = build_tree(src, "inference-translator",
                         "src/inference-translator", opts.dry_run)
    cli_bin = os.path.join(src, "inference-translator", "src", "inference")
    orch_bin = build_tree(src, "orchestrator-translator",
                          "src/orchestrator-translator", opts.dry_run)
    neuron_bin = build_tree(src, "neuron-translator",
                            "src/sigmoid-neuron-translator", opts.dry_run)
    db_bin = None
    if not opts.no_db:
        db_bin = build_tree(src, "data-base-translator",
                            "src/db-translator", opts.dry_run)
    httpfs_bin = None
    if not opts.no_web:
        httpfs_bin = build_tree(src, "httpfs-translator",
                                "src/httpfs", opts.dry_run)

    use_db = db_bin is not None and setup_postgres(opts.dry_run)
    if db_bin is not None and not use_db:
        print("[warn] no usable PostgreSQL: /orchestrate will use "
              "--storage mem (test-only backend, never in production)")

    if use_db:
        mount("/db", prep_node, [db_bin, "--conninfo", "dbname=gnuai"],
              opts.dry_run, settle=2)
    # Stale instance nodes from a previous orchestrator run.
    for n in range(1, 9):
        drop(f"/llm{n}", opts.dry_run)
    # NOTE: the orchestrator only accepts --storage/--instances/--neuron/
    # --no-mount; it has no --httpfs/--fetch options (httpfs is mounted
    # directly on /web below, and the client's /fetch uses it on /page).
    orch_cmd = [orch_bin, "--storage", "db:/db" if use_db else "mem",
                "--instances", "node:/llm", "--neuron", neuron_bin]
    mount("/orchestrate", prep_node, orch_cmd, opts.dry_run, settle=2)
    mount("/inference", prep_dir, [inf_bin], opts.dry_run, settle=1)
    if httpfs_bin is not None:
        mount("/web", prep_dir, [httpfs_bin, opts.url], opts.dry_run)
    # Phase E4 translator: the HTTP/JSON API as a Hurd node (/api).
    api_bin = os.path.join(src, "httpfs-translator", "src",
                           "gnuai-api-translator")
    if os.path.exists(api_bin):
        mount("/api", prep_node,
              [api_bin, "--orchestrate", "/orchestrate", "--db", "/db"],
              opts.dry_run)

    if opts.dry_run:
        return 0

    for node in ("/orchestrate", "/inference/status"):
        try:
            with open(node) as f:
                print(f"--- {node} ---")
                print(f.read())
        except OSError:
            pass

    if opts.train and use_db and os.path.exists(cli_bin):
        # Phase E2: one batch training run so the interactive session
        # starts with a .nn learned from /db (loaded on /llm1 and
        # versioned in the models table by the translator itself).
        print("initial training: /entrainement --train "
              f"--epochs {opts.epochs} (phase E2)")
        script = (f"/entrainement --train --epochs {opts.epochs} "
                  "--out /root/gnuai-model.nn\n/quit\n")
        subprocess.run([cli_bin, "--batch", "-", "--db", "/db"],
                       input=script, text=True, check=False)

    print("stack mounted; launching the interactive client "
          "(/submit /entrainement /status /quit)")
    if os.path.exists(cli_bin):
        argv = ["inference", "--mount", "/inference"]
        if use_db:
            argv += ["--db", "/db"]
        argv += ["--orchestrate", "/orchestrate"]
        try:
            os.execv(cli_bin, argv)
        except OSError as e:
            print(f"[warn] cannot exec {cli_bin}: {e} — falling back to REPL")
    repl("/inference")
    return 0


if __name__ == "__main__":
    sys.exit(main())
