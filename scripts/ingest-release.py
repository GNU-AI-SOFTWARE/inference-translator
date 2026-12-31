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
#
# ---------------------------------------------------------------------
#  DEVELOPER NOTE (Delannoy style)
# ---------------------------------------------------------------------
#  Role of this script: ingest a published release after verifying FIRST
#  the sha256 checksum (sidecar + index.json manifest) then the detached
#  .sig signature when it exists.
#
#  Signature policy (fail-closed, audit):
#    - a .sig present without a usable RELEASE_PUBKEY = REJECT (rc=4);
#    - a release without .sig = REJECT unless --allow-unsigned (or
#      RELEASE_ALLOW_UNSIGNED=1), reserved for test fixtures;
#    - version sorting is semantic (0.10.0 > 0.9.0), never
#      lexicographic;
#    - repo/version come from index.json (attacker-controlled if
#      the directory is served over HTTP): they are SQL-escaped (q()).
# ---------------------------------------------------------------------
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
    # repo/version come from index.json (attacker-controlled when the
    # publish dir is served over HTTP): SQL-quote them like any string
    url = 'release://%s/v%s' % (q(repo), q(version))
    st = status + (':' + q(note) if note else '')
    sql = ("insert into ingest_jobs (source_url, status, records_added)"
           " values ('%s', '%s', %d)"
           % (url, st, 1 if status == 'ok' else 0))
    return psql(db, sql)


def ver_key(v):
    """Semantic sort key: numeric per component, not lexicographic
    ('0.10.0' must sort after '0.9.0')."""
    parts = []
    for comp in str(v).split('.'):
        digits = ''
        while comp[:1].isdigit():
            digits += comp[0]
            comp = comp[1:]
        parts.append((int(digits) if digits else 0, comp))
    return parts


def main():
    ap = argparse.ArgumentParser(
        description='phase 8.1: verified ingestion of a published release')
    ap.add_argument('--dir', required=True, help='publish directory')
    ap.add_argument('--repo', required=True, help='repository name')
    ap.add_argument('--version', default=None, help='release version (default: latest in index)')
    ap.add_argument('--db', default='gnuai', help='PostgreSQL db behind /db')
    ap.add_argument('--allow-unsigned', action='store_true',
                    help='accept a release without a .sig (INSECURE: only for'
                         ' local test fixtures)')
    args = ap.parse_args()
    # SECURITY: no env-var bypass — RELEASE_ALLOW_UNSIGNED=1 silently
    # disabled signature verification in CI/service contexts.  The
    # explicit flag is the only way, and it is printed in the log.

    idx_path = os.path.join(args.dir, 'index.json')
    try:
        idx = json.load(open(idx_path))
    except (OSError, ValueError) as e:
        sys.exit('ingest: cannot read %s: %s' % (idx_path, e))
    releases = idx.get('releases', [])
    if not isinstance(releases, list):
        sys.exit('ingest: malformed %s: "releases" is not a list' % idx_path)
    entries = []
    for r in releases:
        # index.json is attacker-controlled when the publish dir is
        # served over HTTP: skip malformed entries instead of crashing.
        if not isinstance(r, dict):
            continue
        try:
            if r['name'] == args.repo:
                entries.append(r)
        except (KeyError, TypeError):
            continue
    if not entries:
        sys.exit('ingest: no release for %s in %s' % (args.repo, idx_path))
    if args.version:
        entries = [r for r in entries if r.get('version') == args.version]
        if not entries:
            sys.exit('ingest: version %s not found for %s'
                     % (args.version, args.repo))
    rel = sorted(entries, key=lambda r: ver_key(r.get('version', '')))[-1]
    for key in ('artifact', 'sha256', 'version'):
        if key not in rel or not isinstance(rel[key], str):
            sys.exit('ingest: malformed release entry in %s (missing %s)'
                     % (idx_path, key))
    # SECURITY: the artifact name comes from index.json (attacker-
    # controlled over HTTP): it must be a plain file name inside
    # --dir, never a path ('../', absolute, or containing '/').
    artifact = rel['artifact']
    if (not artifact or artifact in ('.', '..') or '/' in artifact
            or '\\' in artifact or os.path.basename(artifact) != artifact):
        sys.exit('ingest: refusing unsafe artifact name %r' % artifact)
    art = os.path.join(args.dir, artifact)
    side = art + '.sha256'
    sig = art + '.sig'
    for p in (art, side):
        if not os.path.exists(p):
            sys.exit('ingest: missing %s' % p)

    # 1. checksum: artifact vs sidecar vs manifest
    actual = sha256_file(art)
    try:
        expected_side = open(side).read().split()[0].strip()
    except (OSError, IndexError) as e:
        sys.exit('ingest: cannot read checksum sidecar %s: %s' % (side, e))
    if actual != expected_side or actual != rel['sha256']:
        record(args.db, args.repo, rel['version'], 'error',
               'sha256 mismatch: %s != %s' % (actual[:16], rel['sha256'][:16]))
        print('# ingest REJECTED: checksum mismatch for %s v%s'
              % (args.repo, rel['version']), file=sys.stderr)
        sys.exit(4)

    # 2. signature: a published .sig MUST be verified — a missing or
    # unusable RELEASE_PUBKEY is a hard failure (fail-closed), and an
    # unsigned release is refused unless --allow-unsigned is given
    pubkey = os.environ.get('RELEASE_PUBKEY', '')
    if os.path.exists(sig):
        if not (pubkey and os.path.exists(pubkey)):
            record(args.db, args.repo, rel['version'], 'error',
                   'signature present but RELEASE_PUBKEY unusable')
            print('# ingest REJECTED: .sig present but RELEASE_PUBKEY missing/'
                  'unreadable for %s v%s' % (args.repo, rel['version']),
                  file=sys.stderr)
            sys.exit(4)
        r = subprocess.run(['openssl', 'dgst', '-sha256',
                            '-verify', pubkey, '-signature', sig, art],
                           capture_output=True, text=True, timeout=60)
        if r.returncode != 0:
            record(args.db, args.repo, rel['version'], 'error',
                   'bad signature')
            print('# ingest REJECTED: bad signature for %s v%s'
                  % (args.repo, rel['version']), file=sys.stderr)
            sys.exit(4)
    elif not args.allow_unsigned:
        record(args.db, args.repo, rel['version'], 'error',
               'unsigned release (--allow-unsigned not given)')
        print('# ingest REJECTED: no .sig for %s v%s and --allow-unsigned '
              'not given' % (args.repo, rel['version']), file=sys.stderr)
        sys.exit(4)

    # 3. duplicate check, then record
    r = psql(args.db, "select count(*) from ingest_jobs where source_url"
                      " = 'release://%s/v%s' and status like 'ok%%'"
             % (q(args.repo), q(rel['version'])))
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
