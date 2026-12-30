#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# Checks the rugnux archive of the cross build: a build that silently made x86-64 programs still packages cleanly.
#
#   tools/ci/check_aarch64_archive.sh <rugnux-*.tgz>
#
# The greps read files and not pipes, as in check_linux_build.sh.
set -euo pipefail

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail() { echo "ERROR: $*"; exit 1; }

echo "checking $1"
mkdir "$tmp/archive"
tar xf "$1" -C "$tmp/archive"
bin=$(find "$tmp/archive" -name rugnux -type f | head -1)
file "$bin" > "$tmp/bin"
cat "$tmp/bin"
grep -q "ARM aarch64" "$tmp/bin" || fail "not an aarch64 binary"
# Nothing of x86 may have leaked in (an ExternalProject not told the target is the classic culprit)
find "$tmp/archive" -type f -exec file {} + > "$tmp/all"
if grep -q "x86-64" "$tmp/all"; then fail "an x86-64 file leaked into the archive"; fi
# Both GPU targets in the fatbin: sm_90 = GH200, sm_121 = GB10
cuobjdump --list-elf "$bin" > "$tmp/elf"
for arch in sm_90 sm_121; do
    grep -q "$arch" "$tmp/elf" || fail "the fatbin has no $arch"
done
echo "aarch64, both GPU targets present"
