<!--
SPDX-License-Identifier: GPL-3.0-or-later
SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
-->

# Données d'entraînement GNU AI (provenance HuggingFace)

Tous les fichiers `.ndjson` de ce répertoire sont au format
`{"content": "user: <prompt>\ngpt: <réponse>"}` (ou `input`/`output`
vectorisés dans le cache). Secrets/tokens sanitizés (REDACTED), dédupliqués
par SHA1. Ne pas dépasser 100 Mo par fichier (limite GitHub) : d'où les shards.

| Répertoire | Source HuggingFace | Lignes | Usage |
|---|---|---|---|
| `python-code.ndjson` | `OpenLLM-France/Claire-Dialogue-French-CC-BY-SA` + local | 45 | amorçage python FR |
| `python-code/part-*.ndjson` | `sahil2801/CodeAlpaca-20k`, `codeparrot/self-instruct-starcoder`, `ise-uiuc/Magicoder-OSS-Instruct-75K` | 64 836 | code Python EN/FR |
| `hf-general/part-*.ndjson` | `Salesforce/wikitext` (wikitext-2), `garage-bAInd/Open-Platypus`, `timdettmers/openassistant-guanaco`, `roneneldan/TinyStories` | 417 276 | général EN (texte, conversations, instructions) |
| `french-conv/part-*.ndjson` | `Volko76/smol-smoltalk-french-instruction-dataset`, `tbboukhari/Alpaca_french_instruct`, `wraps/everyday-conversations-llama3.1-2k-french` | 163 216 | conversations/instructions FR |
| `openscad-code/part-*.ndjson` | `redcathode/thingiverse-openscad`, `ThomasTheMaker/OpenSCAD`, `ThomasTheMaker/Synthetic-OpenSCAD-16WSL`, `mepartha/openscad-vision-sft`, `supergoose/buzz_sources_298_openscad` | 30 024 | code OpenSCAD |

Modèles entraînés (`.nn` v5, topologie 10,20,5) : voir `../hf-data/` local
(`gnuai-hf-full.nn` mse 0.041 sur 765k paires ; `gnuai-openscad.nn` mse 0.011
sur 30k paires OpenSCAD).

Ré-ingestion locale :
```sh
for f in data/*/*.ndjson data/*.ndjson; do
  python3 - "$f" <<'EOF'
import sys, json, hashlib, subprocess, csv, io
src = "hf://github/" + sys.argv[1]
def esc(s):
    b = io.StringIO(); csv.writer(b, quoting=csv.QUOTE_ALL).writerow([s]); return b.getvalue().rstrip("\r\n")
p = subprocess.Popen(["sudo","-u","postgres","psql","-d","gnuai","-q","-c",
  "COPY training_data (source_url, http_status, content, checksum) FROM STDIN WITH (FORMAT csv) ON CONFLICT DO NOTHING".replace(" ON CONFLICT DO NOTHING","")],
  stdin=subprocess.PIPE, text=True)
# (voir scripts/ : préférer la table temporaire + INSERT ... ON CONFLICT)
EOF
done
```
Préférer le script d'ingestion par table temporaire (évite les conflits de
checksum) — voir `scripts/train-from-db.py` pour le cache vectorisé.
