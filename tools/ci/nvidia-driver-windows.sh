#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# nvidia-driver-windows.sh DEST - the NVIDIA driver for GitHub's Windows machines with a GPU, into DEST/driver.exe.
# For another version change the address here, and nvidia-driver-windows.sha256.
set -euo pipefail
list=$(cd "$(dirname "$0")" && pwd)/nvidia-driver-windows.sha256
mkdir -p "$1"
cd "$1"
curl --fail --location --silent --show-error --retry 3 --output driver.exe \
    https://us.download.nvidia.com/tesla/582.16/582.16-data-center-tesla-desktop-winserver-2022-2025-dch-international.exe
sha256sum --check "$list"
