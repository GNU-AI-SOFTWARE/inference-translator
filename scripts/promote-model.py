#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
#
# promote-model.py -- phase 7.5: automatic promotion / rollback.
#
# Closes the loop opened by phase 7.4 (evaluation) and 4.4 (canary):
#
#   1. read the latest eval_runs verdict for the model name in /db;
#   2. verdict "promote" -> export the candidate (max version) and the
#      current prod model (previous version) from the models table,
#      and send a `canary` command to /orchestrate: the candidate is
#      probed on 1/N of the fleet against the prod model, then promoted
#      everywhere or rolled back by the orchestrator itself;
#   3. the deploy decision is journaled as an incident in /db;
#   4. --watchdog --since <epoch>: poll the incidents table for up to
#      60 s; if a regression/rollback incident appears after the
#      deploy, roll back to the previous model on the whole fleet and
#      report the elapsed time (acceptance: rollback < 60 s).
#
# Usage:
#   python3 scripts/promote-model.py --name inference-trained
#   python3 scripts/promote-model.py --name inference-trained --dry-run
#   python3 scripts/promote-model.py --name inference-trained \
#       --watchdog --since $(date +%s)
#
# Exit codes: 0 = promoted (or watchdog stable), 3 = hold (no
# promotion), 4 = rolled back, 1 = error.

import argparse
import json
import subprocess
import sys


def q(s):
    """SQL-quote a string literal."""
    return str(s).replace("'", "''")
import time

WATCHDOG_MAX_S = 60     # acceptance: auto-rollback in under 60 s
WATCHDOG_POLL_S = 5
ROLLBACK_KINDS = ('canary-rollback', 'regression', 'error')


def psql(db, sql):
    r = subprocess.run(['psql', '-d', db, '-tA', '-c', sql],
                       capture_output=True, text=True, timeout=60)
    if r.returncode != 0:
        raise RuntimeError('psql failed: %s' % r.stderr.strip())
    return r.stdout.strip()


def safe_name(name):
    """Filesystem-safe form of a model name (--name is user input and
    used in /tmp output paths): no separators, no '..'."""
    return ''.join(c if (c.isalnum() or c in '-_.') else '_'
                   for c in str(name))[:64] or 'model'


def latest_eval(db, name):
    # SECURITY: --name is user input: SQL-quote it with q().
    row = psql(db, "select model_version, ppl_heldout, qa_score, a4_score,"
                   " verdict from eval_runs where model_name = '%s'"
                   " order by id desc limit 1" % q(name))
    if not row:
        return None
    try:
        v, ppl, qa, a4, verdict = row.split('|')
        return {'version': int(v), 'ppl': float(ppl), 'qa': float(qa),
                'a4': float(a4), 'verdict': verdict}
    except (ValueError, TypeError):
        return None


def model_versions(db, name):
    # SECURITY: SQL-quote the user-supplied name.
    out = psql(db, "select version from models where name = '%s'"
                   " order by version desc" % q(name))
    return [int(v) for v in out.splitlines() if v.strip()]


def export_model(db, name, version, path):
    # models.payload is TEXT holding the bytea hex form ("\x....")
    pl = psql(db, "select payload from models"
                  # SECURITY: SQL-quote the user-supplied name.
                  " where name = '%s' and version = %d" % (q(name), version))
    with open(path, 'wb') as f:
        f.write(bytes.fromhex(pl[2:] if pl.startswith('\\x') else pl))
    return path


def nn_topology(path):
    import importlib.util
    spec = importlib.util.spec_from_file_location(
        'tfd', __file__.rsplit('/', 1)[0] + '/train-from-db.py')
    tfd = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tfd)
    try:
        sizes, _, _ = tfd.load_nn(path)
    except ValueError as e:
        sys.exit('promote: %s' % e)
    return ','.join(map(str, sizes)), sizes[0], sizes[-1]


def orc_cmd(orchestrate, payload):
    # Hurd translator nodes accept O_APPEND writes only; plain open(2)
    # from Python can be rejected with EISDIR, so use os.open with the
    # exact flags and fall back to the shell.
    import os
    try:
        fd = os.open(orchestrate, os.O_WRONLY | os.O_APPEND)
        os.write(fd, (payload + '\n').encode())
        os.close(fd)
    except OSError:
        import base64
        b64 = base64.b64encode((payload + '\n').encode()).decode()
        subprocess.run(['sh', '-c',
                        'echo "$1" | base64 -d >> "$2"',
                        'sh', b64, orchestrate], check=True)
    time.sleep(2.0)   # the orchestrator answers asynchronously
    r = subprocess.run(['cat', orchestrate], capture_output=True,
                       text=True, timeout=30)
    return r.stdout


def db_write_incident(db, kind, model_name, version, note):
    # incidents carries no detail column: the note rides in `kind`
    sql = ("insert into incidents (run_id, instance_id, kind)"
           " values (NULL, NULL, '%s:%s:v%s:%s')"
           # SECURITY: SQL-quote the user-supplied model name.
           % (q(kind), q(model_name), version, note.replace("'", "''")))
    subprocess.run(['psql', '-d', db, '-tA', '-c', sql],
                   capture_output=True, text=True, timeout=60)


def canary(orchestrate, model, previous, topology, n_in, threshold):
    probe_in = [round(0.05 * ((i * 7) % 10), 4) for i in range(n_in)]
    desc = {'command': 'canary', 'model': model, 'previous': previous,
            'threshold': threshold,
            'run': {'instances': 1, 'topologies': [topology],
                    'input': probe_in, 'aggregate': 'mean'}}
    resp = orc_cmd(orchestrate, json.dumps(desc))
    try:
        return json.loads(resp.strip().splitlines()[-1])
    except (ValueError, IndexError):
        return {'decision': 'error', 'raw': resp[-200:]}


def decide(db, name):
    """Pure decision: latest eval verdict + model versions -> plan."""
    ev = latest_eval(db, name)
    vers = model_versions(db, name)
    if not ev:
        return {'action': 'hold', 'reason': 'no eval_runs row'}
    if not vers:
        return {'action': 'hold', 'reason': 'no models archived'}
    cand = max(vers)
    prev = max([v for v in vers if v < cand], default=None)
    if ev['verdict'] != 'promote':
        return {'action': 'hold', 'reason': 'verdict=%s' % ev['verdict'],
                'eval': ev, 'candidate': cand, 'previous': prev}
    if cand != ev['version']:
        return {'action': 'hold',
                'reason': 'eval v%s is not the latest model v%s'
                          % (ev['version'], cand)}
    return {'action': 'promote', 'eval': ev, 'candidate': cand,
            'previous': prev}


def watchdog(db, orchestrate, name, since, previous_path, topology, n_in):
    """Poll incidents for WATCHDOG_MAX_S; roll back on regression."""
    t0 = time.time()
    while time.time() - t0 < WATCHDOG_MAX_S:
        rows = psql(db, "select kind, extract(epoch from detected_at)"
                        " from incidents where detected_at > to_timestamp(%d)"
                        " order by id" % int(since))
        for line in rows.splitlines():
            if not line.strip():
                continue
            kind = line.split('|')[0]
            if kind.split(':')[0] in ROLLBACK_KINDS:
                elapsed = time.time() - t0
                resp = canary(orchestrate, previous_path, previous_path,
                              topology, n_in, 0.0)
                db_write_incident(db, 'auto-rollback', name, '-',
                                  'after %s, %.1fs' % (kind, elapsed))
                return {'action': 'rolled-back', 'trigger': kind,
                        'elapsed_s': elapsed, 'canary': resp}
        time.sleep(WATCHDOG_POLL_S)
    return {'action': 'stable', 'elapsed_s': time.time() - t0}


def main():
    ap = argparse.ArgumentParser(
        description='phase 7.5: promote the winning model via canary, '
                    'watchdog rollback < 60 s')
    ap.add_argument('--db', default='gnuai', help='PostgreSQL db behind /db')
    ap.add_argument('--orchestrate', default='/orchestrate')
    ap.add_argument('--name', default='inference-trained')
    ap.add_argument('--threshold', type=float, default=0.05,
                    help='canary regression threshold')
    ap.add_argument('--dry-run', action='store_true',
                    help='print the decision plan, touch nothing')
    ap.add_argument('--watchdog', action='store_true',
                    help='watch incidents and auto-rollback (< 60 s)')
    ap.add_argument('--since', type=int, default=0,
                    help='epoch of the deploy, for --watchdog')
    args = ap.parse_args()

    if args.watchdog:
        vers = model_versions(args.db, args.name)
        prev = max([v for v in vers if v < max(vers)], default=None)
        if prev is None:
            sys.exit('watchdog: no previous model version')
        ppath = export_model(args.db, args.name, prev,
                             '/tmp/promote-%s-v%d.nn' % (safe_name(args.name), prev))
        topo, n_in, _ = nn_topology(ppath)
        res = watchdog(args.db, args.orchestrate, args.name, args.since,
                       ppath, topo, n_in)
        print(json.dumps(res))
        print('# watchdog: %s in %.1fs' % (res['action'], res['elapsed_s']),
              file=sys.stderr)
        sys.exit(0 if res['action'] in ('stable', 'rolled-back') else 1)

    plan = decide(args.db, args.name)
    print(json.dumps(plan))
    if plan['action'] != 'promote':
        print('# hold: %s' % plan['reason'], file=sys.stderr)
        sys.exit(3)
    if args.dry_run:
        print('# dry-run: would canary candidate v%s (previous v%s)'
              % (plan['candidate'], plan['previous']), file=sys.stderr)
        sys.exit(0)

    cand_path = export_model(args.db, args.name, plan['candidate'],
                             '/tmp/promote-%s-v%d.nn'
                             % (safe_name(args.name), plan['candidate']))
    topo, n_in, _ = nn_topology(cand_path)
    prev_path = None
    if plan['previous'] is not None:
        prev_path = export_model(args.db, args.name, plan['previous'],
                                 '/tmp/promote-%s-v%d.nn'
                                 % (safe_name(args.name), plan['previous']))
    else:
        prev_path = cand_path
    resp = canary(args.orchestrate, cand_path, prev_path, topo, n_in,
                  args.threshold)
    print('# canary response: %s' % json.dumps(resp), file=sys.stderr)
    decision = resp.get('decision', 'error')
    if decision == 'promote':
        db_write_incident(args.db, 'deploy', args.name, plan['candidate'],
                          'canary score %.4f >= %.4f'
                          % (resp.get('score', 0), 1 - args.threshold))
        print('# promoted v%s fleet-wide' % plan['candidate'],
              file=sys.stderr)
        sys.exit(0)
    db_write_incident(args.db, 'deploy-rejected', args.name,
                      plan['candidate'], 'canary score %.4f'
                      % resp.get('score', 0))
    print('# rolled back (score %.4f)' % resp.get('score', 0),
          file=sys.stderr)
    sys.exit(4)


if __name__ == '__main__':
    main()
