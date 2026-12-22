#!/usr/bin/env python3
"""Génère un corpus NDJSON d'entraînement Python pour GNU AI (/db training_data).

Sources :
  1. Docstrings de la stdlib locale (pydoc) — vraie documentation Python.
  2. Contenus internet récupérés via web_search (IndentationError, exceptions,
     requests) + records canoniques d'erreurs courantes (SyntaxError 'return'
     outside function, NameError, TypeError, ...).

Format par ligne (protocole data-base-translator) :
  {"table": "training_data", "row": {"source_url": ..., "http_status": 200,
   "content": ..., "checksum": "<sha256 64 hex>"}}
"""
import hashlib
import json
import pydoc
import sys

OUT = sys.argv[1] if len(sys.argv) > 1 else "/home/claire/GNU-AI/hf-data/python-corpus.ndjson"
MAX_CONTENT = 4000

MODULES = [
    "json", "os", "sys", "re", "io", "pathlib", "collections", "itertools",
    "functools", "datetime", "math", "random", "string", "textwrap",
    "argparse", "logging", "subprocess", "threading", "asyncio", "typing",
    "dataclasses", "enum", "abc", "contextlib", "operator", "heapq",
    "bisect", "array", "queue", "socket", "http.client", "urllib.request",
    "email", "csv", "configparser", "pickle", "gzip", "shutil", "tempfile",
    "unittest", "doctest", "pydoc", "inspect", "traceback", "warnings",
    "builtins", "exceptions",
]

WEB_RECORDS = [
    ("https://openpython.org/articles/python-indentationerror-fix",
     "Python IndentationError: unexpected indent — fix: use consistent 4-space "
     "indentation per block, never mix tabs and spaces, remove extra indent "
     "on lines that are not part of a block. Example: def greet(): print('Hello') "
     "then an extra-indented print('World') raises IndentationError; align both prints "
     "at the same level inside the function."),
    ("https://docs.python.org/3/tutorial/errors.html",
     "Python exceptions: try/except/else/finally. try holds the risky code; except "
     "catches specific exceptions (never bare except:); else runs only on success; "
     "finally always runs for cleanup. Prefer 'with open(...) as f' for files. "
     "Example: try: data = open('data.txt').read() except FileNotFoundError: "
     "print('not found') else: print(data) finally: print('done')."),
    ("https://requests.readthedocs.io/en/latest/user/quickstart/",
     "Python requests: import requests; r = requests.get(url); r.status_code; "
     "r.json(); r.raise_for_status(). POST: requests.post(url, json=data, headers=...). "
     "Query params: requests.get(url, params={'k':'v'}). Always handle errors with "
     "try/except requests.exceptions.RequestException."),
    ("https://docs.python.org/3/library/exceptions.html",
     "SyntaxError: 'return' outside function — cause: a 'return' statement is not "
     "indented inside a 'def' block (it sits at module level). Fix: indent the return "
     "so it belongs to the function body, e.g. 'def lambda_handler(event, context):' "
     "followed by an indented 'return response'. Python reports the line number of the "
     "misplaced return (e.g. line 29) — check the indentation of that exact line."),
    ("https://docs.python.org/3/library/exceptions.html",
     "Common Python errors: NameError (name not defined — check spelling/variable defined "
     "before use); TypeError (wrong type for an operation, e.g. 'int' + 'str' — convert "
     "with int()/str()); IndexError (list index out of range — check len(list)); "
     "KeyError (missing dict key — use dict.get(key, default)); ModuleNotFoundError "
     "(module not installed — pip install <module>). Each traceback ends with "
     "'File ..., line N' then the error class and message: read that line and the one "
     "above it."),
]


def record(source_url, content):
    content = content.strip()
    if len(content) > MAX_CONTENT:
        content = content[:MAX_CONTENT]
    return {
        "table": "training_data",
        "row": {
            "source_url": source_url,
            "http_status": 200,
            "content": content,
            "checksum": hashlib.sha256(content.encode("utf-8")).hexdigest(),
        },
    }


def main():
    n = 0
    with open(OUT, "w", encoding="utf-8") as f:
        # 1. stdlib locale via pydoc
        for mod in MODULES:
            try:
                doc = pydoc.plain(pydoc.render_doc(mod))
            except Exception:
                try:
                    doc = pydoc.render_doc(mod)
                except Exception:
                    continue
            if not doc or len(doc.strip()) < 200:
                continue
            f.write(json.dumps(record(f"python-stdlib://{mod}", doc),
                               ensure_ascii=False) + "\n")
            n += 1
        # 2. contenu internet + canonique
        for url, content in WEB_RECORDS:
            f.write(json.dumps(record(url, content), ensure_ascii=False) + "\n")
            n += 1
    print(f"{n} records écrits dans {OUT}")


if __name__ == "__main__":
    main()
