#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# gnuai-hello-python.sh — demande à GNU AI d'écrire un « hello world » en
# Python, via la stack hôte (launch_inference_host.sh, mode batch).
#
# Usage :
#   sh gnuai-hello-python.sh                 # prompt par défaut (hello world)
#   sh gnuai-hello-python.sh "ta question"   # prompt personnalisé
#
# La réponse (code colorisé si TTY) est affichée, puis la stack s'arrête.

set -u
here=$(cd "$(dirname "$0")" && pwd)
PROMPT=${1:-"écris un programme hello world en python"}

printf '%s\n/quit\n' "$PROMPT" | sh "$here/launch_inference_host.sh" --batch -
