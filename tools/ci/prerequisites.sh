#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2027 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# The steps of the job "Prerequisites" of both workflows (.gitea/ and .github/workflows/build_and_test.yml):
# each step of the job calls this script with the name of one step, so what runs here is what runs there.
#
#   tools/ci/prerequisites.sh                  # every step, in the order of the job
#   tools/ci/prerequisites.sh scorer docs      # the named steps
#
# Steps: scorer docs frontend generated audit client client-async. `frontend` takes the pages that `docs` wrote
# to public/. `generated` runs update_version.sh, which rewrites and stages files: it wants a committed tree.
#
# Needs the network (pip, npm, the OpenAPI generator), Node.js 22, and Python 3.12 or newer; `generated` and the
# clients need Java too. $PYTHON names the Python for the scorer and the clients (default python3).
set -euo pipefail
cd "$(dirname "$0")/../.."

python=${PYTHON:-python3}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

step() {
    case $1 in
    scorer)
        # The tests of the battery's own scorer and of the limits of the end-to-end test, and its manifests
        # against the pages that describe their datasets. No data and no rugnux needed
        "$python" -m venv "$tmp/scorer"
        "$tmp/scorer/bin/pip" install -q gemmi numpy h5py
        cd tools/battery
        "$tmp/scorer/bin/python" test_score.py
        "$tmp/scorer/bin/python" test_e2e.py
        "$tmp/scorer/bin/python" doc_check.py
        ;;
    docs)
        bash make_doc.sh
        ;;
    frontend)
        # What `make frontend` does, with the documentation built above
        cd frontend
        npm ci
        npm run lint
        npm run build
        npm run licenses
        npm run redocly
        cp -a ../public dist/docs
        ;;
    generated)
        # update_version.sh writes the version and the generated code; run again, it must change nothing
        if [ -n "$(git status --porcelain --untracked-files=no)" ]; then
            echo "prerequisites.sh generated: commit the changes first (git status shows some)" >&2
            exit 1
        fi
        bash update_version.sh
        git diff --exit-code HEAD
        ;;
    audit)
        # Never fails: an advisory published today must not stop a build or a release. It leaves a warning
        # here; .github/workflows/frontend.yml is where a pull request fails on it.
        cd frontend
        npm run check:audit || echo "::warning title=npm audit::a package the frontend ships has a known vulnerability, see the log of this step"
        ;;
    client)
        bash gen_python_client.sh sync
        # As a user installs it, with what it depends on: a version on pypi.org cannot be replaced
        "$python" -m venv "$tmp/client"
        "$tmp/client/bin/pip" install -q dist/jfjoch_client-*.whl
        "$tmp/client/bin/python" -c "import jfjoch_client; jfjoch_client.DefaultApi()"
        ;;
    client-async)
        bash gen_python_client.sh async
        "$python" -m venv "$tmp/client_async"
        "$tmp/client_async/bin/pip" install -q dist/jfjoch_client_async-*.whl
        "$tmp/client_async/bin/python" -c "import jfjoch_client_async; jfjoch_client_async.DefaultApi"
        ;;
    *)
        echo "prerequisites.sh: no step $1" >&2
        exit 2
        ;;
    esac
}

[ $# -gt 0 ] || set -- scorer docs frontend generated audit client client-async
for name in "$@"; do
    echo "== prerequisites.sh $name"
    (step "$name")
done
