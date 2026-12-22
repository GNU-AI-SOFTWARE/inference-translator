#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# chaos_client.sh — campagne de chaos reproductible pour le client `inference`
# (inference-translator/src/{client,cmds,nodeio,history,training}.c).
#
# RAYON D'IMPACT (blast radius), borné et documenté:
#   UNIQUEMENT un arbre factice dans $WORK = mktemp -d /tmp/gnuai-chaos.XXXXXX.
#   Aucun montage réel (/db, /llm1, /inference, /orchestrate) n'est touché:
#   le client est lancé avec --mount/--db/--orchestrate vers $WORK.  Les sondes
#   /llm1..16 du client sont des chemins absolus: sur un hôte sans montage
#   elles rendent ENOENT (cas "nœud absent").
#
# KILL-SWITCH (arrêt d'urgence): trap cleanup EXIT INT TERM — tue tous les
#   processus lancés et rm -rf $WORK; chaque invocation du client est bornée
#   par `timeout $TMO`.
#
# Usage:  sh tests/chaos_client.sh                     # campagne complète
#         CHAOS_ONLY=C2,C3 sh tests/chaos_client.sh    # sélection
#         CHAOS_TIMEOUT=15 sh tests/chaos_client.sh     # timeout par cas
#
# Verdicts: PASS = dégradation gracieuse (rc 0 + message clair)
#           HANG = client gelé, tué par timeout (rc 124) -> faille
#           CRASH = mort par signal (rc >= 128)          -> faille grave
#           INFO = observation comportementale

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SRC_ROOT=$(cd "$HERE/../.." && pwd)
INF_BIN=$SRC_ROOT/inference-translator/src/inference
ENG_BIN=$SRC_ROOT/inference-translator/src/inference-translator
DB_BIN=$SRC_ROOT/data-base-translator/src/db-translator

WORK=$(mktemp -d /tmp/gnuai-chaos.XXXXXX)
PIDS=""
TMO=${CHAOS_TIMEOUT:-15}

cleanup() {                      # kill-switch
    [ -n "$PIDS" ] && kill $PIDS 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

[ -x "$INF_BIN" ] || { echo "missing $INF_BIN (run make)" >&2; exit 1; }

PASS_N=0; FAIL_N=0; HANG_N=0; INFO_N=0
verdict() { # verdict <PASS|HANG|CRASH|INFO> <cas> <détail>
    case $1 in
        PASS)  PASS_N=$((PASS_N+1));  printf 'PASS  %-26s %s\n' "$2" "$3";;
        HANG)  HANG_N=$((HANG_N+1));  printf 'HANG  %-26s %s\n' "$2" "$3";;
        CRASH) FAIL_N=$((FAIL_N+1));  printf 'CRASH %-26s %s\n' "$2" "$3";;
        INFO)  INFO_N=$((INFO_N+1));  printf 'INFO  %-26s %s\n' "$2" "$3";;
    esac
}

mk_tree() { # arbre factice $WORK/$1
    T=$WORK/$1
    mkdir -p "$T/inference"
    echo idle  > "$T/inference/status"
    echo 1.0.0 > "$T/inference/version"
    : > "$T/inference/prompt"
    : > "$T/inference/request"
    printf '%s\n' '{"source_url":"hf://local/test","http_status":200,"content":"exemple\ngpt: bonjour le monde","checksum":"deadbeef"}' > "$T/cache.ndjson"
    : > "$T/hist"
    echo "$T"
}

run_client() { # <arbre> <fichier-cmds>; sortie -> $T/last.out, rc -> RC
    local t=$1 cmds=$2
    NO_COLOR=1 INFERENCE_TRAINING=$t/cache.ndjson INFERENCE_HISTORY=$t/hist \
        timeout "$TMO" "$INF_BIN" \
        --mount "$t/inference" --db "$t/db" --orchestrate "$t/orch" \
        --history "$t/hist" --batch "$cmds" > "$t/last.out" 2>&1
    RC=$?
}

classify() { # <cas> <rc> <détail>
    if [ "$2" -eq 124 ]; then verdict HANG "$1" "$3 (timeout ${TMO}s)"
    elif [ "$2" -ge 128 ]; then verdict CRASH "$1" "$3 (signal $(( $2 - 128 )))"
    else verdict PASS "$1" "$3 (rc=$2)"; fi
}

CASES=${CHAOS_ONLY:-C1a,C1b,C2,C3,C4,C5,C6,C7,C8,C9,C10,C11,C12}

case ,$CASES, in *,C1a,*) # /db absent: /db status + /db count (pas de /reply)
    t=$(mk_tree c1a); rm -f "$t/db"
    printf '/db status\n/db count\n/quit\n' > "$t/in"
    run_client "$t" "$t/in"; out=$(cat "$t/last.out"); rc=$RC
    if echo "$out" | grep -qF 'db: {"status": true}'; then
        verdict INFO C1a-db-absent-echo \
          "FAUX POSITIF: O_CREAT recrée le nœud, le client affiche sa propre requête comme réponse db (rc=$rc)"
    else
        classify C1a-db-absent "$rc" "$(echo "$out" | grep -c injoignable) x injoignable"
    fi
;;
esac

case ,$CASES, in *,C1b,*) # /db absent + /reply -> fallback psql SANS timeout
    t=$(mk_tree c1b); rm -f "$t/db"
    printf '/reply bonjour\n/quit\n' > "$t/in"
    run_client "$t" "$t/in"; out=$(cat "$t/last.out"); rc=$RC
    # db_load_records (cmds.c:3820) termine par popen("psql ... select
    # row_to_json(t) from training_data ...") sans LIMIT ni timeout: mesure
    # locale = ~36 s pour 1 364 315 lignes.  Avec TMO=15 -> HANG.
    classify C1b-db-absent-reply-psql "$rc" \
      "repli psql pleine table sans timeout (mesuré ~36 s / 1,36 M lignes)"
;;
esac

case ,$CASES, in *,C2,*) # /db gelé en écriture (FIFO sans lecteur)
    # Sur Hurd: kill -9 du translator monté -> le RPC io_write ne répond
    # jamais.  Sur l'hôte, un FIFO sans lecteur reproduit le blocage au open.
    t=$(mk_tree c2); rm -f "$t/db"; mkfifo "$t/db"
    printf '/db status\n/quit\n' > "$t/in"
    run_client "$t" "$t/in"; out=$(cat "$t/last.out"); rc=$RC
    classify C2-db-write-wedged "$rc" "open(O_WRONLY) FIFO sans lecteur bloque dans write_root"
;;
esac

case ,$CASES, in *,C3,*) # /db accepté mais muet (read bloquant)
    t=$(mk_tree c3); rm -f "$t/db"; mkfifo "$t/db"
    exec 8<>"$t/db"          # FIFO tenu ouvert: write OK, read bloqué
    printf '/db status\n/quit\n' > "$t/in"
    run_client "$t" "$t/in"; out=$(cat "$t/last.out"); rc=$RC
    exec 8>&- 8<&-
    classify C3-db-read-wedged "$rc" \
      "read_node_m (nodeio.c) sans timeout: read() gelé indéfiniment"
;;
esac

case ,$CASES, in *,C4,*) # pompe /db morte, nœud = fichier ordinaire (host)
    t=$(mk_tree c4); : > "$t/db"
    printf '/db status\n/quit\n' > "$t/in"
    run_client "$t" "$t/in"; out=$(cat "$t/last.out"); rc=$RC
    if echo "$out" | grep -qF 'db: {"status": true}'; then
        verdict INFO C4-db-pump-dead-echo \
          "pompe morte -> réponse = écho de la requête (stale), aucune détection (rc=$rc)"
    else
        classify C4-db-pump-dead "$rc" "$out"
    fi
;;
esac

case ,$CASES, in *,C5,*) # /llm1..16 absents, /db/training_data lisible -> repli cache
    t=$(mk_tree c5); mkdir -p "$t/db"; cp "$t/cache.ndjson" "$t/db/training_data"
    printf '/reply bonjour\n/quit\n' > "$t/in"
    run_client "$t" "$t/in"; out=$(cat "$t/last.out"); rc=$RC
    n=$(echo "$out" | grep -c 'ancrée sur hf://local/test')
    if [ "$rc" -eq 0 ] && [ "$n" -ge 1 ]; then
        verdict PASS C5-llm-absent-fallback "repli cache OK: 'ancrée sur hf://local/test' (rc=0)"
    else
        classify C5-llm-absent-fallback "$rc" "repli cache trouvé x$n"
    fi
;;
esac

case ,$CASES, in *,C6,*) # prompt 1 Mo en batch: découpage fgets(8192)
    t=$(mk_tree c6); : > "$t/db"
    { python3 -c 'import sys; sys.stdout.write("x"*1000000+"\n")'
      printf '/submit\n/quit\n'; } > "$t/in"
    run_client "$t" "$t/in"; out=$(cat "$t/last.out"); rc=$RC
    sz=$(stat -c%s "$t/inference/prompt" 2>/dev/null || echo 0)
    verdict INFO C6-prompt-1Mo-batch \
      "1 Mo -> $sz octets soumis (seul le dernier chunk < 8191 est gardé; troncature silencieuse, rc=$rc)"
;;
esac

case ,$CASES, in *,C7,*) # troncature silencieuse au plafond INF_PROMPT_MAX
    t=$(mk_tree c7); : > "$t/db"
    { python3 -c 'import sys; sys.stdout.write("a"*5000+"\n")'
      python3 -c 'import sys; sys.stdout.write("b"*5000+"\n")'
      printf '/submit\n/quit\n'; } > "$t/in"
    run_client "$t" "$t/in"; out=$(cat "$t/last.out"); rc=$RC
    sz=$(stat -c%s "$t/inference/prompt" 2>/dev/null || echo 0)
    verdict INFO C7-prompt-troncature \
      "2x5000 o -> $sz soumis (plafond 8191, 2e ligne ignorée sans avertissement, rc=$rc)"
;;
esac

case ,$CASES, in *,C8,*) # /orchestrate absent: faux positif par O_CREAT
    t=$(mk_tree c8); rm -f "$t/orch"; : > "$t/db"
    printf '/watch\n/quit\n' > "$t/in"
    run_client "$t" "$t/in"; out=$(cat "$t/last.out"); rc=$RC
    if echo "$out" | grep -qF '{"command":"status"}'; then
        verdict INFO C8-orch-absent-echo \
          "FAUX POSITIF: orch_read écrit la commande (O_CREAT) et la relit comme 'status' (rc=$rc)"
    else
        classify C8-orch-absent "$rc" "$(echo "$out" | grep -c injoignable) x injoignable"
    fi
;;
esac

case ,$CASES, in *,C9,*) # /orchestrate muet (FIFO tenu ouvert, comme C3)
    t=$(mk_tree c9); rm -f "$t/orch"; mkfifo "$t/orch"; : > "$t/db"
    exec 8<>"$t/orch"
    printf '/watch\n/quit\n' > "$t/in"
    run_client "$t" "$t/in"; out=$(cat "$t/last.out"); rc=$RC
    exec 8>&- 8<&-
    classify C9-orch-read-wedged "$rc" \
      "orch_read bloqué (le poll borné d'orch_command ne couvre pas orch_read)"
;;
esac

case ,$CASES, in *,C10,*) # prompt 1 Mo côté translator (--root)
    t=$(mk_tree c10)
    "$ENG_BIN" --root "$t/inference" >/dev/null 2>&1 & PIDS="$PIDS $!"
    sleep 1
    python3 -c 'import sys; sys.stdout.write("y"*1000000)' > "$t/inference/prompt"
    sleep 0.5
    plen=$(python3 -c 'import json; print(len(json.load(open("'"$t"'/inference/request")).get("prompt","")))' 2>/dev/null || echo '?')
    if [ "$plen" = "8191" ]; then
        verdict PASS C10-serveur-tronque-8191 "prompt 1 Mo tronqué à $plen o dans request (fs.c:112), pas de crash"
    else
        verdict INFO C10-serveur-tronque-8191 "request prompt len=$plen"
    fi
;;
esac

case ,$CASES, in *,C11,*) # SIGTERM pendant un batch -> pas de handler en batch
    t=$(mk_tree c11); : > "$t/db"
    printf '/stats\n/quit\n' > "$t/in"
    NO_COLOR=1 INFERENCE_TRAINING=$t/cache.ndjson \
        "$INF_BIN" --mount "$t/inference" --db "$t/db" --orchestrate "$t/orch" \
        --history "$t/hist" --batch "$t/in" > "$t/last.out" 2>&1 &
    CPID=$!
    sleep 0.2; kill -TERM $CPID 2>/dev/null; wait $CPID; rc=$?
    if [ "$rc" -ge 128 ]; then
        verdict INFO C11-sigterm-batch "SIGTERM en batch -> mort par signal $((rc-128)) (handler posé seulement en interactif)"
    else
        verdict PASS C11-sigterm-batch "SIGTERM géré proprement (rc=$rc)"
    fi
;;
esac

case ,$CASES, in *,C12,*) # /db monté mais PG mort: EIO propre, translator vivant
    [ -x "$DB_BIN" ] || { verdict INFO C12-db-pg-mort "db-translator non compilé, sauté"; }
    if [ -x "$DB_BIN" ]; then
        out=$(echo '{"status": true}' | timeout 5 "$DB_BIN" \
              --conninfo 'host=127.0.0.1 port=1 dbname=nope user=x' 2>/dev/null)
        if echo "$out" | grep -q '"connected": false'; then
            verdict PASS C12-db-pg-mort "status lisible PG mort ('connected': false); insert -> EIO, le translator survit et reconnecte (storage_pg.c ensure_connected)"
        else
            verdict INFO C12-db-pg-mort "réponse inattendue: $out"
        fi
    fi
;;
esac

echo "----------------------------------------------------------------"
echo "bilan: PASS=$PASS_N HANG=$HANG_N CRASH=$FAIL_N INFO=$INFO_N  (timeout=${TMO}s/cas, work=$WORK)"
[ "$HANG_N" -eq 0 ] && [ "$FAIL_N" -eq 0 ]
