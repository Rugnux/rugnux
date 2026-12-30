#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# Installs the package of the PCIe driver and has dkms compile it for the kernel of the distribution. Loads nothing.
# As root in a container of the distribution, as dkms and the kernel headers are installed too.
#
#   tools/ci/check_driver_package.sh <directory with the packages>
#
# The package builds for the running kernel when it is installed, and says nothing if that fails: here it fails, as
# the kernel of a container is not that of its distribution. Hence the build of its own below.
set -euo pipefail

if command -v apt-get; then
    apt-get update
    apt-get -y install --no-install-recommends linux-headers-generic make "$(ls "$1"/jfjoch-driver-dkms*.deb)"
    headers=$(ls -d /usr/src/linux-headers-*-generic)
    kernel=${headers#/usr/src/linux-headers-}
else
    dnf -y install epel-release
    dnf -y install kernel-devel make "$(ls "$1"/jfjoch-driver-dkms*.rpm)"
    headers=$(ls -d /usr/src/kernels/*)
    kernel=${headers##*/}
fi
module=$(basename /usr/src/jfjoch-*)   # jfjoch-<version>
# Where dkms looks for the headers. Not its --kernelsourcedir, with which it runs "make mrproper" there first
mkdir -p "/lib/modules/$kernel"
ln -sfn "$headers" "/lib/modules/$kernel/build"
dkms build -m jfjoch -v "${module#jfjoch-}" -k "$kernel" ||
    { cat /var/lib/dkms/jfjoch/*/build/make.log; exit 1; }
modinfo "$(find /var/lib/dkms/jfjoch -name 'jfjoch.ko*')"
