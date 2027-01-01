#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2027 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# The steps of the job "build:linux-aarch64:rugnux" of both workflows: rugnux for aarch64, cross-compiled on
# x86-64. Each step of the job calls this script with the name of one step.
#
#   tools/ci/linux_aarch64.sh                    # every step, in the order of the job
#   tools/ci/linux_aarch64.sh configure build    # the named steps
#
# Steps: configure build test check. $BUILD is the build directory, a directory of the source tree as the tests
# look for ../../tests (default build-aarch64); $JOBS is the number of ninja's jobs (default: ninja's own).
#
# Made for the build image (the `image:` of the job), which carries the aarch64 compiler, the RHEL 8 libraries,
# the toolchain file and qemu-aarch64, after `tools/ci/install-cuda.sh sbsa`; tools/ci/local.sh runs it so.
set -euo pipefail
cd "$(dirname "$0")/../.."
build=${BUILD:-build-aarch64}

step() {
    case $1 in
    configure)
        # Not the flags of the x86-64 build: -march=x86-64-v3 is one an aarch64 compiler
        # rejects. The aarch64 baseline already has NEON and a vectorised round, so the Eigen gap
        # that flag closes on x86 does not exist here.
        # sm_90 = GH200 (Grace Hopper, e.g. ALPS), sm_121 = GB10 (DGX Spark). One tarball, both.
        cmake -G Ninja -S . -B "$build" \
            -DCMAKE_TOOLCHAIN_FILE=/opt/aarch64/toolchain.cmake \
            -DCMAKE_BUILD_TYPE=Release \
            -DJFJOCH_RUGNUX_ONLY=ON \
            -DJFJOCH_USE_CUDA=ON \
            -DJFJOCH_CUDA_ARCHITECTURES="90;121"
        ;;
    build)
        cmake --build "$build" ${JOBS:+-j $JOBS} --target package jfjoch_portable_test
        ;;
    test)
        # Under an emulator. Without the four slowest tests, which take 80% of the time; they run on real arm64
        # (Gitea: the Mac; GitHub: the job install:linux-aarch64, which runs them all).
        cd "$build/tests"
        qemu-aarch64 ./jfjoch_portable_test '[portable]~"Portable_FFBIDXIndexerCPU_CentredLattices"~"Portable_FFBIDXIndexerCPU_SyntheticStill"~"BraggPredictionRot_ColumnRangeKeepsEveryReflection"~"RotationIndexer judges a tilt no mounting can have on the spots"' -r console -r junit::out=catch2-linux-aarch64.xml
        ;;
    check)
        tools/ci/check_aarch64_archive.sh "$build"/rugnux-*.tgz
        ;;
    *)
        echo "linux_aarch64.sh: no step $1" >&2
        exit 2
        ;;
    esac
}

[ $# -gt 0 ] || set -- configure build test check
for name in "$@"; do
    echo "== linux_aarch64.sh $name"
    (step "$name")
done
