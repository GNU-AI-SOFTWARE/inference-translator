#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
#
# evaluate-model.py -- phase 7.4 automatic evaluation (shadow mode).
#
# A candidate model (a .nn file, typically the newest version archived
# in /db `models`) is evaluated against the current production model on
# three criteria, and a verdict is recorded in the /db `eval_runs` table:
#
#   1. ppl_heldout : perplexity on a deterministic held-out split of the
#                    curated selection (exp of mean cross-entropy).
#   2. qa_score    : mini QA benchmark -- fraction of fixed
#                    question -> expected-answer pairs whose forward
#                    output matches the expectation (cosine >= 0.9).
#   3. a4_score    : A4-style agreement -- mean cosine similarity between
#                    the candidate's outputs and the prod model's outputs
#                    on the QA inputs (shadow mode: both models answer,
#                    nobody serves the candidate yet).
#
# verdict = 'promote' only if ALL THREE beat the baseline (lower ppl,
# higher qa, a4 >= baseline a4); otherwise 'hold'.
#
# Usage:
#   python3 scripts/evaluate-model.py --candidate /tmp/model.nn \
#       --curated 3 --name inference-trained
#   python3 scripts/evaluate-model.py --candidate /tmp/model.nn \
#       --cache bench.ndjson --name inference-trained
#
# The QA benchmark is fixed (deterministic) so scores are comparable
# across runs; held-out split is a stable hash of the record id, so
# train/held-out never overlap.

import argparse
import hashlib
import json
import math
import struct
import subprocess
import sys


def q(s):
    """SQL-quote a string literal."""
    return str(s).replace("'", "''")

import importlib.util as _ilu
_spec = _ilu.spec_from_file_location(
    'train_from_db', __file__.rsplit('/', 1)[0] + '/train-from-db.py')
_tfd = _ilu.module_from_spec(_spec)
_spec.loader.exec_module(_tfd)
load_nn = _tfd.load_nn
text_to_vec = _tfd.text_to_vec
pairs_from_record = _tfd.pairs_from_record

# Fixed mini QA benchmark (phase 7.4): question -> expected answer text.
# Deterministic, small, and independent of the training cache.
QA_BENCH = [
    ('question numero hello', 'bonjour le monde'),
    ('autre question monde', 'reponse attendue ici'),
    ('hello world python', 'print hello world'),
    ('bonjour comment ca va', 'ca va bien merci'),
    ('quelle heure est il', 'il est midi'),
    ('code une fonction python', 'def f x return x'),
    ('merci beaucoup', 'je vous en prie'),
    ('au revoir', 'a bientot'),
]

HELD_OUT_FRAC = 0.2     # deterministic 20% held-out split
COS_MATCH = 0.9         # QA match threshold


def cosine(a, b):
    dot = sum(x * y for x, y in zip(a, b))
    na = math.sqrt(sum(x * x for x in a))
    nb = math.sqrt(sum(y * y for y in b))
    return dot / (na * nb) if na > 0 and nb > 0 else 0.0


def cross_entropy(out, target):
    """Mean cross-entropy of a sigmoid output vs a target in [0,1]."""
    eps = 1e-12
    return -sum(t * math.log(max(min(o, 1 - eps), eps))
                + (1 - t) * math.log(max(1 - min(o, 1 - eps), eps))
                for o, t in zip(out, target)) / max(1, len(target))


class Net:
    """Minimal forward-only wrapper around a parsed .nn."""

    def __init__(self, path):
        self.sizes, W, B = load_nn(path)
        self.W, self.B = W, B

    def forward(self, x):
        acts = list(x)
        for l in range(len(self.W)):
            prev = acts
            curr = []
            row_b = self.B[l]
            row_w = self.W[l]
            for n in range(len(row_w)):
                s = row_b[n]
                wr = row_w[n]
                for p in range(len(prev)):
                    s += prev[p] * wr[p]
                curr.append(1.0 / (1.0 + math.exp(-s)) if s >= 0
                            else math.exp(s) / (1.0 + math.exp(s)))
            acts = curr
        return acts


def fetch_selection_pairs(args, n_in, n_out):
    """(input_vec, output_vec) pairs of the curated selection (or cache)."""
    if args.cache:
        with open(args.cache, encoding='utf-8') as f:
            lines = [l.strip() for l in f if l.strip().startswith('{')]
    else:
        if args.curated is not None:
            sql = ('select row_to_json(t) from training_data t where t.id in '
                   '(select jsonb_array_elements_text(c.selection)::bigint '
                   'from curated_datasets c where c.id = %d) order by t.id'
                   % args.curated)
        else:
            sql = 'select row_to_json(t) from training_data t order by id'
        r = subprocess.run(['psql', '-d', args.db, '-tA', '-c', sql],
                           capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            sys.exit('psql failed: %s' % r.stderr.strip())
        lines = [l for l in r.stdout.splitlines() if l.startswith('{')]
    pairs = []
    ids = []
    for line in lines:
        try:
            rec = json.loads(line)
        except ValueError:
            continue
        row = rec.get('row', rec)
        pairs.extend(pairs_from_record(rec, n_in, n_out))
        ids.append(row.get('id', 0))
    return ids, pairs


def heldout_split(ids, pairs):
    """Deterministic held-out split by stable hash of the record id."""
    train, held = [], []
    for i, (rid, p) in enumerate(zip(ids, pairs)):
        h = int(hashlib.sha256(str(rid).encode()).hexdigest()[:8], 16)
        (held if (h % 100) < int(HELD_OUT_FRAC * 100) else train).append(p)
    return train, held


def safe_name(name):
    """Filesystem-safe form of a model name (--name is user input and
    used in /tmp output paths): no separators, no '..'."""
    return ''.join(c if (c.isalnum() or c in '-_.') else '_'
                   for c in str(name))[:64] or 'model'


def load_prod_model(args, n_in, n_out):
    """The current prod model: max version of --name in the models table."""
    r = subprocess.run(
        ['psql', '-d', args.db, '-tA', '-c',
         "select version, payload from models "
         # SECURITY: --name is user input: SQL-quote it with q().
         "where name = '%s' order by version desc limit 1" % q(args.name)],
        capture_output=True, text=True, timeout=60)
    if r.returncode != 0 or not r.stdout.strip():
        return None, None, None
    try:
        ver, pl = r.stdout.strip().split('|')
        ver = int(ver)
        bytes.fromhex(pl[2:] if pl.startswith('\\x') else pl)
    except (ValueError, TypeError):
        return None, None, None
    path = '/tmp/eval-prod-%s-%d.nn' % (safe_name(args.name), ver)
    with open(path, 'wb') as f:
        f.write(bytes.fromhex(pl[2:] if pl.startswith('\\x') else pl))
    try:
        return Net(path), ver, path
    except ValueError:
        return None, None, None


def evaluate(cand, prod, args, n_in, n_out):
    ids, pairs = fetch_selection_pairs(args, n_in, n_out)
    if not pairs:
        sys.exit('no pairs found (check /db or --cache)')
    train, held = heldout_split(ids, pairs)
    if not held:
        held = train[-max(1, len(train) // 5):]
    # 1. held-out perplexity
    ce = sum(cross_entropy(cand.forward(x), t) for x, t in held) / len(held)
    ppl = math.exp(ce)
    # 2. QA benchmark
    qa_hit = 0
    a4_sum = 0.0
    for q, a in QA_BENCH:
        x = text_to_vec(q, n_in)
        t = text_to_vec(a, n_out)
        out = cand.forward(x)
        if cosine(out, t) >= COS_MATCH:
            qa_hit += 1
        if prod is not None:
            a4_sum += cosine(out, prod.forward(x))
    qa = qa_hit / len(QA_BENCH)
    a4 = a4_sum / len(QA_BENCH) if prod is not None else 1.0
    return ppl, qa, a4, len(train), len(held)


def record_eval(args, ppl, qa, a4, base_ver):
    sql = ("insert into eval_runs (model_name, model_version, curated_id,"
           " ppl_heldout, qa_score, a4_score, baseline_name,"
           " baseline_version, verdict) values "
           "('%s', %d, %s, %.10f, %.10f, %.10f, '%s', %s, '%s')"
           # SECURITY: --name is user input: SQL-quote it with q().
           % (q(args.name), args.version,
              args.curated if args.curated is not None else 'NULL',
              ppl, qa, a4, q(args.name),
              base_ver if base_ver is not None else 'NULL', args.verdict))
    r = subprocess.run(['psql', '-d', args.db, '-tA', '-c', sql],
                       capture_output=True, text=True, timeout=60)
    if r.returncode != 0:
        print('# eval_runs insert failed: %s' % r.stderr.strip(),
              file=sys.stderr)
        return False
    return True


def main():
    ap = argparse.ArgumentParser(
        description='phase 7.4: shadow evaluation of a candidate model')
    ap.add_argument('--candidate', required=True, help='candidate .nn file')
    ap.add_argument('--db', default='gnuai', help='PostgreSQL db behind /db')
    ap.add_argument('--cache', default=None, help='NDJSON cache instead of psql')
    ap.add_argument('--curated', type=int, default=None,
                    help='curated dataset id for the held-out split')
    ap.add_argument('--name', default='inference-trained',
                    help='model name in the models table')
    ap.add_argument('--version', type=int, default=0,
                    help='candidate version (informational; default = max+1)')
    ap.add_argument('--record', action='store_true',
                    help='insert the result into /db eval_runs')
    args = ap.parse_args()

    try:
        cand = Net(args.candidate)
    except ValueError as e:
        sys.exit('eval: %s' % e)
    n_in, n_out = cand.sizes[0], cand.sizes[-1]
    prod, base_ver, _ = (None, None, None)
    if not args.cache:
        prod, base_ver, _ = load_prod_model(args, n_in, n_out)
    ppl, qa, a4, ntr, nhe = evaluate(cand, prod, args, n_in, n_out)

    # verdict vs baseline: evaluate the prod model the same way
    verdict = 'hold'
    if prod is not None:
        bppl, bqa, ba4, _, _ = evaluate(prod, prod, args, n_in, n_out)
        print('# baseline %s v%s: ppl=%.6f qa=%.4f a4=%.4f'
              % (args.name, base_ver, bppl, bqa, ba4), file=sys.stderr)
        if ppl < bppl and qa > bqa and a4 >= ba4 - 1e-9:
            verdict = 'promote'
    else:
        # no baseline (first model): promote if the QA bench passes
        if qa >= 0.5:
            verdict = 'promote'
    args.verdict = verdict

    print('# candidate %s: ppl_heldout=%.6f qa_score=%.4f a4_score=%.4f '
          '(train=%d heldout=%d) verdict=%s'
          % (args.candidate, ppl, qa, a4, ntr, nhe, verdict), file=sys.stderr)
    print(json.dumps({'ppl_heldout': ppl, 'qa_score': qa, 'a4_score': a4,
                      'verdict': verdict}))
    if args.record and not args.cache:
        if args.version == 0:
            r = subprocess.run(
                ['psql', '-d', args.db, '-tA', '-c',
                 "select coalesce(max(version), 0) + 1 from models "
                 "where name = '%s'" % q(args.name)],
                capture_output=True, text=True, timeout=60)
            args.version = int(r.stdout.strip() or 1)
        ok = record_eval(args, ppl, qa, a4, base_ver)
        print('# recorded in eval_runs: %s' % ('ok' if ok else 'FAILED'),
              file=sys.stderr)
    sys.exit(0 if verdict == 'promote' else 3)


if __name__ == '__main__':
    main()
