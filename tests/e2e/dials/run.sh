#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# run.sh JFJOCH_HDF5_TEST - DIALS reads the files of the writer, in every NXmx layout. Needs the programs of DIALS
# on PATH, as in the image dials/dials. The files go to test01 ... test04 in the current directory.
#
# Every case still runs when an earlier one fails, and the summary at the end decides the result.
set -euo pipefail
HDF5_TEST=$(realpath "$1")
TESTS=$(cd "$(dirname "$0")/../.." && pwd)
DATA=$TESTS/test_data/compression_benchmark.h5
WORK=$PWD
# Unquoted on use: these are two arguments, not one.
CELL="space_group=P43212 unit_cell=78.551,78.551,36.914,90.000,90.000,90.000"

# dials.import before xia2.ssx, checking the image COUNT: dxtbx reports a short scan
# rather than failing when it cannot reach every image, and xia2.ssx still succeeds on
# the images it did get, so an exit code alone does not notice. Multi-file NXmxLegacy is
# deliberately not here: dxtbx reads only the first data file of a legacy master (it takes
# one dataset out of NXdata and indexes it globally), so that combination cannot pass until
# the limitation is fixed upstream.
dials_case() { # <dir> <prefix> <jfjoch_hdf5_test flags...>
    local dir=$1 prefix=$2; shift 2
    rm -rf "$dir"; mkdir -p "$dir"; cd "$dir"
    "$HDF5_TEST" "$DATA" "$@" -o "$prefix"
    dials.import "${prefix}_master.h5" | tee import.log
    grep -q "num images: 100" import.log || { echo "DIALS did not read all 100 images"; return 1; }
    xia2.ssx image="${prefix}_master.h5" $CELL
}
dials_legacy() { dials_case test01 legacy -n100; }
dials_vds()    { dials_case test02 vds    -n100 -f25 -V; }
# -S writes <prefix>_master.h5, not <prefix>.h5 - naming this wrong meant xia2.ssx was
# pointed at a file that never existed, so the integrated format went untested.
dials_single() { dials_case test03 single -n100 -S; }
# Everything above writes an UNTILTED detector, where every plausible encoding of the tilt
# agrees exactly - so none of it constrains the NXmx transformation chain. This does.
dials_tilted() {
    rm -rf test04; mkdir -p test04; cd test04
    "$HDF5_TEST" "$DATA" -n1 -S -o geom
    dials.python "$TESTS/nxmx_geometry_dials_test.py" geom_master.h5
}

fail=0
summary=""
for t in dials_legacy dials_vds dials_single dials_tilted; do
    echo "::group::$t"
    # Run the subshell as a command of its own and test $? afterwards. A subshell used
    # directly as an `if` condition has its `set -e` ignored, so the case would carry on
    # past its first failure and report only the last command's status.
    set +e
    ( set -e; cd "$WORK"; "$t" )
    rc=$?
    set -e
    if [ "$rc" -eq 0 ]; then
        summary="$summary  PASS  $t"$'\n'
    else
        summary="$summary  FAIL  $t (exit $rc)"$'\n'; fail=1
    fi
    echo "::endgroup::"
done
echo "===== DIALS tests ====="
printf '%s' "$summary"
exit "$fail"
