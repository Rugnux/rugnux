#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# Checks the rugnux archive of the cross build: a build that silently made x86-64 programs still packages cleanly,
# and so does one that needs a library or a glibc the user's machine does not have.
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
# As check_linux_build.sh has it for x86-64: only the C and C++ runtime is linked dynamically, and the glibc of
# RHEL 8 is new enough. With readelf alone, as the objdump of an x86-64 machine may not read aarch64
readelf -d "$bin" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' > "$tmp/needed"
if grep -vE '^(ld-linux-aarch64|libc|libm|libdl|libpthread|librt|libstdc\+\+|libgcc_s)\.so' "$tmp/needed"; then fail "rugnux needs the libraries above"; fi
readelf -V "$bin" | grep -oE 'GLIBC_[0-9.]+' | sort -uV | tail -1 > "$tmp/glibc"
[ "$(sort -V "$tmp/glibc" <(echo GLIBC_2.28) | tail -1)" = GLIBC_2.28 ] || fail "rugnux needs $(cat "$tmp/glibc"), RHEL 8 has 2.28"
# Both GPU targets in the fatbin: sm_90 = GH200, sm_121 = GB10
cuobjdump --list-elf "$bin" > "$tmp/elf"
for arch in sm_90 sm_121; do
    grep -q "$arch" "$tmp/elf" || fail "the fatbin has no $arch"
done
echo "aarch64, only system libraries, $(cat "$tmp/glibc"), both GPU targets present"
