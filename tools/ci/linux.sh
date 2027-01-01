#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2027 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# The steps of the job "build:linux-x86_64" of both workflows: the one build of all that is shipped for x86-64
# Linux. Each step of the job calls this script with the name of one step.
#
#   tools/ci/linux.sh                    # every step, in the order of the job
#   tools/ci/linux.sh configure build    # the named steps
#
# Steps: configure build test package check. $BUILD is the build directory, a directory of the source tree as the
# tests look for ../../tests (default build); $JOBS is the number of ninja's jobs (default: ninja's own).
#
# Made for the build image (the `image:` of the job) after tools/ci/install-cuda.sh; tools/ci/local.sh runs it
# so. The install rules pack what they find in frontend/dist and $BUILD/docs_html.
set -euo pipefail
cd "$(dirname "$0")/../.."
build=${BUILD:-build}

step() {
    case $1 in
    configure)
        # Architecture and link-time optimisation of the x86-64 Linux build. Both are deliberately absent
        # from CMakeLists.txt so a site can pick its own (x86-64-v4 on an AVX-512 cluster, -march=native,
        # or the plain baseline); CI pins what it ships.
        #
        # -flto=auto needs GCC >= 10; the image puts gcc-toolset-13 on PATH. Measured on rugnux
        # against an otherwise identical build: 7-10% fewer retired instructions and a 9% smaller binary,
        # but only ~1.5% off the wall clock, because the offline pipeline is GPU- and I/O-bound rather
        # than CPU-instruction-bound. It costs about 3x on an INCREMENTAL rebuild (one file plus link,
        # 9.8 s -> 30.1 s), which is why it belongs here and not in CMakeLists: CI always builds from
        # scratch and ships the result, so it pays the link once and a developer never pays it at all.
        # Every run has it, on a branch too: what the tests saw is what is released. It costs about 12 minutes.
        #
        # Not CMAKE_INTERPROCEDURAL_OPTIMIZATION, which is the tidier spelling and would cover MSVC too:
        # built and linked fine (CUDA included, and it does not reach .cu either way), but measured 3%
        # MORE retired instructions than -flto=auto - 396.9 G vs 384.9 G over three runs each against a
        # 0.45% run-to-run spread, so the gap is real. It also leaves two dependencies (FFTW, libzmq) out
        # of LTO that the flag reaches, and it did not switch CMAKE_AR to gcc-ar here, so the one
        # correctness argument for it did not materialise either.
        # CMAKE_BUILD_RPATH_USE_ORIGIN: the test jobs run the programs from wherever they unpack them
        cmake -G Ninja -S . -B "$build" -DCMAKE_BUILD_TYPE=Release -DJFJOCH_VIEWER_BUILD=ON \
            -DJFJOCH_INSTALL_DRIVER_SOURCE=ON -DCMAKE_BUILD_RPATH_USE_ORIGIN=ON \
            -DCMAKE_CXX_FLAGS="-march=x86-64-v3 -flto=auto" -DCMAKE_C_FLAGS="-march=x86-64-v3 -flto=auto"
        ;;
    build)
        ninja -C "$build" ${JOBS:+-j $JOBS} all jfjoch_plugin_test_files
        ;;
    test)
        cd "$build/tests"
        ./jfjoch_test "[portable]" -r console -r junit::out=catch2-linux.xml
        ;;
    package)
        # jfjoch, writer, viewer, rugnux and driver as .rpm and .deb; viewer, rugnux and XDS plugin as .tgz
        cd "$build"
        cpack -G "TGZ;RPM;DEB"
        ls -l *.tgz *.rpm *.deb
        ;;
    check)
        tools/ci/check_linux_build.sh "$build"
        ;;
    *)
        echo "linux.sh: no step $1" >&2
        exit 2
        ;;
    esac
}

[ $# -gt 0 ] || set -- configure build test package check
for name in "$@"; do
    echo "== linux.sh $name"
    (step "$name")
done
