#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2027 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# The steps of the job "test:unit" of both workflows, on what tools/ci/linux.sh built.
#
#   tools/ci/unit_tests.sh shard <seed> <part>   # one of the four parts of jfjoch_test (1 to 4), tests in the
#                                                # order of the seed: CI gives the number of the run
#   tools/ci/unit_tests.sh enospc                # a full disk under HDF5, and the writing benchmark
#
# $BUILD is the build directory, a directory of the source tree (default build). The dataset of tests/data comes from LFS
# (git lfs pull --include 'tests/data/*.h5').
set -euo pipefail
cd "$(dirname "$0")/../.."
build=${BUILD:-build}

case ${1:-} in
shard)
    cd "$build/tests"
    ./jfjoch_test --rng-seed "$2" --shard-count 4 --shard-index $(($3 - 1)) -r console -r junit::out=catch2-unit-tests-$3.xml | tee test.log
    # Without the dataset of LFS the cases that need it are skipped, and a skip does not fail
    grep -q "rotation=yes" test.log
    ;;
enospc)
    cd "$build/tests"
    LD_PRELOAD=./enospc_shim.so ./jfjoch_hdf5_enospc_test HDF5File_enospc
    LD_PRELOAD=./enospc_shim.so ./jfjoch_hdf5_enospc_test FileWriter_enospc
    cd ../tools
    ./jfjoch_hdf5_test ../../tests/test_data/compression_benchmark.h5
    ;;
*)
    echo "usage: unit_tests.sh shard <seed> <part> | enospc" >&2
    exit 2
    ;;
esac
