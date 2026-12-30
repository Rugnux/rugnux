#!/bin/bash
# SPDX-FileCopyrightText: 2024 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only

set -euo pipefail

# Build the Sphinx HTML documentation.
#
# Usage: make_doc.sh [output_dir]
#   output_dir   where the rendered HTML is written (default: ./public).
#                Relative paths are resolved against the caller's working
#                directory, so the frontend build can point this at frontend/dist/docs.
#
# Needs Python 3.12 or newer with its venv module (docs/requirements.txt is resolved for 3.12+)
# and network access for pip. python3.13 or python3.12 is taken if there is one, else python3;
# set $PYTHON to name another.

OUT="${1:-public}"

if [ -z "${PYTHON:-}" ]; then
    for candidate in python3.13 python3.12 python3; do
        if command -v "$candidate" >/dev/null 2>&1; then
            PYTHON="$candidate"
            break
        fi
    done
fi
if [ -z "${PYTHON:-}" ]; then
    echo "make_doc.sh: no python3 found; the documentation needs Python 3.12 or newer" >&2
    exit 1
fi
if ! "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 12))' 2>/dev/null; then
    echo "make_doc.sh: $PYTHON is $("$PYTHON" --version 2>&1), the documentation needs Python 3.12 or newer." >&2
    echo "Install python3.12 or newer, or set PYTHON to one: PYTHON=/path/to/python3.13 $0 $*" >&2
    exit 1
fi
echo "Using $PYTHON ($("$PYTHON" --version 2>&1))"

# Resolve the output directory to an absolute path before we change directories.
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"

# Run from the repository root regardless of where the script was invoked from.
cd "$(dirname "$0")"

# The venv and Sphinx's doctrees go to a temporary directory, removed however we leave: the source
# tree stays clean and the output holds only what is published.
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

"$PYTHON" -m venv "$WORK/venv"
source "$WORK/venv/bin/activate"

# Every package is pinned with its hashes, so pip installs exactly that set or stops.
pip install --require-hashes -r docs/requirements.txt

# A warning in a hand-written page fails the build: a link to a page or heading that is not there,
# a directive that did not parse. docs/conf.py silences the broken-link warning because of the
# generated docs/python_client pages; here it is on (the -D line is conf.py's list without
# 'myst.xref_missing'), and the warnings of those pages are only printed.
sphinx-build -b html -d "$WORK/doctrees" -w "$WORK/warnings" \
    -D suppress_warnings=myst.header docs "$OUT"

if grep -v '/docs/python_client/' "$WORK/warnings"; then
    echo "make_doc.sh: the warnings above are in hand-written pages" >&2
    exit 1
fi
