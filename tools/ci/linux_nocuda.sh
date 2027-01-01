#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2027 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# The steps of the job "check:linux-x86_64:nocuda" of both workflows. Nothing of it is released: it finds code
# that compiles or links only with CUDA. Each step of the job calls this script with the name of one step.
#
#   tools/ci/linux_nocuda.sh                # every step, in the order of the job
#   tools/ci/linux_nocuda.sh all test       # the named steps
#
# Steps: all writer test sanitizers. $BUILD is the build directory, a directory of the source tree as the tests look
# for ../../tests (default build; the writer alone goes to $BUILD-writer, the sanitizer build to $BUILD-sanitizers); $JOBS is the number of ninja's jobs
# (default: ninja's own).
#
# Made for the build image (the `image:` of the job), which has the static Qt; tools/ci/local.sh runs it so.
set -euo pipefail
cd "$(dirname "$0")/../.."
build=${BUILD:-build}

step() {
    case $1 in
    all)
        cmake -G Ninja -S . -B "$build" -DCMAKE_BUILD_TYPE=Release -DJFJOCH_USE_CUDA=OFF -DJFJOCH_VIEWER_BUILD=ON
        ninja -C "$build" ${JOBS:+-j $JOBS}
        ;;
    writer)
        # As docs/DEPLOYMENT.md gives it for a machine that only writes files
        cmake -G Ninja -S . -B "$build-writer" -DCMAKE_BUILD_TYPE=Release -DJFJOCH_WRITER_ONLY=ON
        ninja -C "$build-writer" ${JOBS:+-j $JOBS} jfjoch_writer
        ;;
    test)
        cd "$build/tests"
        ./jfjoch_test "[portable]" -r console -r junit::out=catch2-linux-nocuda.xml
        ;;
    sanitizers)
        # The portable tests again under the address and undefined-behaviour sanitizers, in a build of its own.
        # Without CUDA, in whose libraries the sanitizers hang. Left out of the undefined-behaviour checks: the
        # three on null pointers, with which GCC 13 does not compile abseil (Ceres brings it), and the one on
        # alignment, which the vendored bitshuffle fails with its unaligned 16-bit stores.
        flags="-fsanitize=address,undefined -fno-sanitize=null,nonnull-attribute,returns-nonnull-attribute,alignment"
        flags="$flags -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g1"
        cmake -G Ninja -S . -B "$build-sanitizers" -DCMAKE_BUILD_TYPE=Release -DJFJOCH_USE_CUDA=OFF \
            -DCMAKE_CXX_FLAGS="$flags" -DCMAKE_C_FLAGS="$flags"
        ninja -C "$build-sanitizers" ${JOBS:+-j $JOBS} jfjoch_portable_test
        cd "$build-sanitizers/tests"
        timeout 1800 ./jfjoch_portable_test "[portable]"
        ;;
    *)
        echo "linux_nocuda.sh: no step $1" >&2
        exit 2
        ;;
    esac
}

[ $# -gt 0 ] || set -- all writer test sanitizers
for name in "$@"; do
    echo "== linux_nocuda.sh $name"
    (step "$name")
done
