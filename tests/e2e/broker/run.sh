#!/bin/bash
# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only

# Tests of the real jfjoch_broker through its Python client; docs/TESTS.md describes them.
#
#   tests/e2e/broker/run.sh <jfjoch_broker> [<jfjoch_writer>] [pytest options]
#
# JFJOCH_FRONTEND=<directory of the built frontend> tests the web page too, in a Chromium that is downloaded for it
# (its libraries, about 20 packages, have to be on the system: playwright install-deps chromium).
#
# JFJOCH_CLIENT=<wheel of jfjoch-client> tests with that client. Without it the client is generated from
# broker/jfjoch_api.yaml of this checkout, which needs java, wget and Maven Central.
#
# Needs Python 3.12 and the network.
# WORK=<directory> keeps the client, the logs and the files written; without it they go to a temporary directory
# that is removed after a good run. The JUnit report is $WORK/junit.xml, or $JUNIT if set.

set -e

if [ ! -x "$1" ]; then
    echo "usage: $0 <jfjoch_broker> [<jfjoch_writer>] [pytest options]" >&2
    exit 2
fi
export JFJOCH_BROKER=$(realpath "$1")
shift
if [ -x "$1" ]; then
    export JFJOCH_WRITER=$(realpath "$1")
    shift
fi

HERE=$(cd "$(dirname "$0")" && pwd)
SOURCE=$(cd "$HERE/../../.." && pwd)
TEMPORARY=$([ -z "$WORK" ] && echo yes || true)
WORK=$(realpath -m "${WORK:-$(mktemp -d)}")
mkdir -p "$WORK"
JUNIT=$(realpath -m "${JUNIT:-$WORK/junit.xml}")

# The client is made again only if something it is made of has changed.
STAMP=$(cat "$SOURCE"/{VERSION,gen_python_client.sh,get_openapi_generator.sh,broker/jfjoch_api.yaml} "$HERE/requirements.txt" $JFJOCH_CLIENT | sha256sum)
if [ "$(cat "$WORK/stamp" 2>/dev/null)" != "$STAMP" ]; then
    rm -rf "$WORK/venv" "$WORK/client"
    python3.12 -m venv "$WORK/venv"
    "$WORK/venv/bin/pip" install --quiet --disable-pip-version-check -r "$HERE/requirements.txt"
    if [ -z "$JFJOCH_CLIENT" ]; then
        mkdir "$WORK/client"
        cp "$SOURCE"/{VERSION,gen_python_client.sh,get_openapi_generator.sh} "$WORK/client"
        ln -s "$SOURCE/broker" "$WORK/client/broker"
        if ! (cd "$WORK/client" && PATH="$WORK/venv/bin:$PATH" bash gen_python_client.sh sync) > "$WORK/client.log" 2>&1; then
            tail -50 "$WORK/client.log"
            exit 1
        fi
        JFJOCH_CLIENT=$(echo "$WORK"/client/dist/*.whl)
    fi
    "$WORK/venv/bin/pip" install --quiet --disable-pip-version-check "$JFJOCH_CLIENT"
    echo "$STAMP" > "$WORK/stamp"
fi

if [ -n "$JFJOCH_FRONTEND" ]; then
    export JFJOCH_FRONTEND=$(realpath "$JFJOCH_FRONTEND")
    export PLAYWRIGHT_BROWSERS_PATH="$WORK/browsers"
    "$WORK/venv/bin/playwright" install --only-shell chromium > "$WORK/browser.log" 2>&1 || { cat "$WORK/browser.log"; exit 1; }
fi

# The stand-in for a DECTRIS detector needs port 80: in a network of our own where the system allows one.
PRIVATE_NETWORK=()
if unshare -rn ip link set lo up 2>/dev/null; then
    PRIVATE_NETWORK=(unshare -rn sh -c 'ip link set lo up && exec "$@"' sh)
fi

cd "$HERE"
export PYTHONDONTWRITEBYTECODE=1
# pytest ends itself after the time limits of pytest.ini; timeout is for the case that it cannot.
timeout --kill-after=10 600 "${PRIVATE_NETWORK[@]}" "$WORK/venv/bin/python" -m pytest -p no:cacheprovider \
    --basetemp="$WORK/tests" --junitxml="$JUNIT" "$@"

if [ -n "$TEMPORARY" ]; then
    rm -rf "$WORK"
fi
