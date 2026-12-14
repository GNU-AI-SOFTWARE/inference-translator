#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
"""Boot the whole GNU AI translator stack on GNU/Hurd, then drop into
the interactive `inference` client.

Run as root inside the VM (e.g. over `ssh -p 2222 root@127.0.0.1`):

    python3 /root/launch_inference.py                 # full stack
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
import os
import shutil
import subprocess
import sys
import time


DRY = False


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
        # Prefer records that have a gpt: answer
        if "\ngpt:" in clower:
            score += 2
        best.append((score, url, content))
    if not best:
        return None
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


def repl(mount_point):
    """Minimal fallback client over the /inference nodes.

    Supports /submit (write prompt, poll status, show text answer from
    /db training data) and /reply <question> (probe /llm1..N, send input
    vector, read neuron output + text answer).
    """
    print("inference REPL (fallback): type a prompt, /reply QUESTION, "
          "/sigmoid, /quit to exit")
    turn = 0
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
                print(f"  {ans['answer']}")
            continue
        # Default: /submit semantics — write to /inference/prompt
        with open(os.path.join(mount_point, "prompt"), "w") as f:
            f.write(line + "\n")
        for _ in range(50):
            with open(os.path.join(mount_point, "status")) as f:
                st = f.read().strip()
            if st and st != "idle":
                break
            time.sleep(0.2)
        for node in ("status", "request", "urls"):
            try:
                with open(os.path.join(mount_point, node)) as f:
                    print(f"--- {node} ---")
                    print(f.read())
            except OSError as e:
                print(f"({node}: {e})")
        # Text answer from training data
        ans = db_search_answer(line.strip())
        if ans:
            print(f"💬 réponse (ancrée sur {ans['source']}, score {ans['score']}):")
            print(f"  {ans['answer']}")


def text_to_vector(text, size):
    """Byte histogram of text — same as inf_text_to_vector in neuron.c."""
    vec = [0.0] * size
    for ch in text.encode("utf-8", errors="replace"):
        vec[ch % size] += 1.0
    total = sum(vec) or 1.0
    return [v / total for v in vec]


def main():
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
