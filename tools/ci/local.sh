#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2027 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# Jobs of CI on your own machine, before a push or without one. It calls the scripts that the workflows call
# (.gitea/ and .github/workflows/build_and_test.yml), so there is nothing here to keep in step with them.
#
#   tools/ci/local.sh                  # the job "Prerequisites": a minute and a half
#   tools/ci/local.sh nocuda           # the job check:linux-x86_64:nocuda
#   tools/ci/local.sh linux            # the job build:linux-x86_64: what is shipped, with LTO, and its checks
#   tools/ci/local.sh aarch64          # the job build:linux-aarch64:rugnux
#   tools/ci/local.sh prerequisites linux
#
# `linux` and `aarch64` pack the pages and the frontend that `prerequisites` left in public/ and frontend/dist.
# The builds run in the build image that the workflow names, with docker ($DOCKER names another program), as root
# as in CI, and leave build-ci-<job>/ in the source tree. $JOBS is the number of ninja's jobs.
# Not here: Windows, macOS, and the jobs that need a GPU, the data sets or a secret.
set -euo pipefail
cd "$(dirname "$0")/../.."

image=$(sed -n 's/^ *image: \(ghcr\.io\/rugnux\/build-image[^ ]*\).*/\1/p' .gitea/workflows/build_and_test.yml | head -1)

in_image() {   # in_image <build directory> <commands>
    # The checkout belongs to another user than the container's root, and so would what root builds
    "${DOCKER:-docker}" run --rm --init -v "$PWD:$PWD" -w "$PWD" -e BUILD="$1" -e JOBS "$image" bash -ec \
        "git config --global --add safe.directory '$PWD'; trap 'chown -R $(id -u):$(id -g) $1*' EXIT; $2"
}

docs_html() {   # what the job's download of the artifact "prerequisites" puts into the build directory
    mkdir -p "$1"
    rm -rf "$1/docs_html"
    cp -a public "$1/docs_html"
}

[ $# -gt 0 ] || set -- prerequisites
for job in "$@"; do
    case $job in
    prerequisites)
        tools/ci/prerequisites.sh
        ;;
    nocuda)
        in_image build-ci-nocuda "tools/ci/linux_nocuda.sh"
        ;;
    linux)
        docs_html build-ci-linux
        in_image build-ci-linux "tools/ci/install-cuda.sh && tools/ci/linux.sh"
        ;;
    aarch64)
        docs_html build-ci-aarch64
        in_image build-ci-aarch64 "tools/ci/install-cuda.sh sbsa && tools/ci/linux_aarch64.sh"
        ;;
    *)
        echo "local.sh: no job $job" >&2
        exit 2
        ;;
    esac
done
