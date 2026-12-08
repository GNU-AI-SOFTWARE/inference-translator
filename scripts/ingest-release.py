#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
#
# ingest-release.py -- phase 8.1: ingest a published release with
# checksum (and signature) verification BEFORE anything is recorded.
#
# Source: a publish directory (local path, served over HTTP by /web)
# containing index.json + <artifact> + <artifact>.sha256 [+ .sig].
#
# Verification order:
#   1. sha256(artifact) must equal the .sha256 sidecar AND the
#      index.json manifest entry;
#   2. if a .sig exists and RELEASE_PUBKEY is set, openssl verifies the
#      detached signature.
# Only then is the release recorded in /db ingest_jobs
# (source_url = release://<repo>/v<version>, status ok).  Any mismatch
# records status=error and exits 4 — nothing unverified enters /db.
#
# Usage:
#   python3 scripts/ingest-release.py --dir /srv/releases --repo neuron-translator
#   python3 scripts/ingest-release.py --dir /srv/releases --repo neuron-translator \
#       --version 0.1.2
#   RELEASE_PUBKEY=/path/to/release.pub python3 scripts/ingest-release.py ...
#
# Exit codes: 0 = verified + ingested (or duplicate), 4 = checksum/
# signature mismatch, 1 = other error.

import argparse
import hashlib
import json
import os
import subprocess
import sys


def q(s):
    """SQL-quote a string literal."""
    return str(s).replace("'", "''")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def psql(db, sql):
    r = subprocess.run(['psql', '-d', db, '-tA', '-c', sql],
                       capture_output=True, text=True, timeout=60)
    return r


def record(db, repo, version, status, note=''):
    url = 'release://%s/v%s' % (repo, version)
    sql = ("insert into ingest_jobs (source_url, status, records_added)"
           " values ('%s', '%s', %d)"
           % (url, status + (':' + note.replace("'", "''") if note else ''),
              1 if status == 'ok' else 0))
    return psql(db, sql)


def main():
    ap = argparse.ArgumentParser(
        description='phase 8.1: verified ingestion of a published release')
    ap.add_argument('--dir', required=True, help='publish directory')
    ap.add_argument('--repo', required=True, help='repository name')
    ap.add_argument('--version', default=None, help='release version (default: latest in index)')
    ap.add_argument('--db', default='gnuai', help='PostgreSQL db behind /db')
    args = ap.parse_args()

    idx_path = os.path.join(args.dir, 'index.json')
    try:
        idx = json.load(open(idx_path))
    except (OSError, ValueError) as e:
        sys.exit('ingest: cannot read %s: %s' % (idx_path, e))
    entries = [r for r in idx.get('releases', []) if r['name'] == args.repo]
    if not entries:
        sys.exit('ingest: no release for %s in %s' % (args.repo, idx_path))
    if args.version:
        entries = [r for r in entries if r['version'] == args.version]
        if not entries:
            sys.exit('ingest: version %s not found for %s'
                     % (args.version, args.repo))
    rel = sorted(entries, key=lambda r: r['version'])[-1]
    art = os.path.join(args.dir, rel['artifact'])
    side = art + '.sha256'
    sig = art + '.sig'
    for p in (art, side):
        if not os.path.exists(p):
            sys.exit('ingest: missing %s' % p)

    # 1. checksum: artifact vs sidecar vs manifest
    actual = sha256_file(art)
    expected_side = open(side).read().split()[0].strip()
    if actual != expected_side or actual != rel['sha256']:
        record(args.db, args.repo, rel['version'], 'error',
               'sha256 mismatch: %s != %s' % (actual[:16], rel['sha256'][:16]))
        print('# ingest REJECTED: checksum mismatch for %s v%s'
              % (args.repo, rel['version']), file=sys.stderr)
        sys.exit(4)

    # 2. signature, when published and a pubkey is available
    pubkey = os.environ.get('RELEASE_PUBKEY', '')
    if os.path.exists(sig):
        if pubkey and os.path.exists(pubkey):
            r = subprocess.run(['openssl', 'dgst', '-sha256',
                                '-verify', pubkey, '-signature', sig, art],
                               capture_output=True, text=True, timeout=60)
            if r.returncode != 0:
                record(args.db, args.repo, rel['version'], 'error',
                       'bad signature')
                print('# ingest REJECTED: bad signature for %s v%s'
                      % (args.repo, rel['version']), file=sys.stderr)
                sys.exit(4)
        else:
            print('# ingest: .sig present but no RELEASE_PUBKEY, '
                  'signature not verified (checksum verified)',
                  file=sys.stderr)

    # 3. duplicate check, then record
    r = psql(args.db, "select count(*) from ingest_jobs where source_url"
                      " = 'release://%s/v%s' and status like 'ok%%'"
             % (args.repo, rel['version']))
    if r.returncode == 0 and r.stdout.strip() not in ('', '0'):
        print('# ingest: %s v%s already ingested (duplicate)'
              % (args.repo, rel['version']), file=sys.stderr)
        print(json.dumps({'repo': args.repo, 'version': rel['version'],
                          'sha256': actual, 'status': 'duplicate'}))
        sys.exit(0)
    r = record(args.db, args.repo, rel['version'], 'ok',
               'sha256=' + actual[:16])
    if r.returncode != 0:
        sys.exit('ingest: /db record failed: %s' % r.stderr.strip())
    print('# ingest OK: %s v%s sha256=%s'
          % (args.repo, rel['version'], actual), file=sys.stderr)
    print(json.dumps({'repo': args.repo, 'version': rel['version'],
                      'sha256': actual, 'status': 'ok'}))
    sys.exit(0)


if __name__ == '__main__':
    main()
