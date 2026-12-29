#!/bin/bash
# trial: the library sources and code generators of the build, one after the other as CMake does it
set -euo pipefail; mkdir -p "$1"; cd "$1"; n=0
while read -r u; do n=$((n+1)); curl -fsSL --retry 3 -o $n "$u"; done <<EOF
https://github.com/ceres-solver/ceres-solver/archive/0c70ed3a1a2d6ba47c06c7e8b3b040880bc474db.tar.gz
https://github.com/abseil/abseil-cpp/archive/9ac7062b1860d895fb5a8cbf58c3e9ef8f674b5f.tar.gz
https://github.com/zlib-ng/zlib-ng/archive/refs/tags/2.3.3.tar.gz
https://github.com/gabime/spdlog/archive/refs/tags/v1.17.0.tar.gz
https://github.com/facebook/zstd/archive/refs/tags/v1.5.7.tar.gz
https://github.com/HDFGroup/hdf5/archive/refs/tags/2.2.0.tar.gz
https://github.com/catchorg/Catch2/archive/refs/tags/v3.16.0.tar.gz
https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.56.0.tar.gz
https://github.com/zeromq/libzmq/archive/refs/tags/v4.3.5.tar.gz
https://gitlab.com/libtiff/libtiff/-/archive/v4.7.2/libtiff-v4.7.2.tar.gz
https://gitlab.com/libeigen/eigen/-/archive/3.4.1/eigen-3.4.1.tar.gz
https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-4.2.0/mbedtls-4.2.0.tar.bz2
https://github.com/slsdetectorgroup/slsDetectorPackage/archive/refs/tags/8.0.2.tar.gz
https://github.com/slsdetectorgroup/slsDetectorPackage/archive/refs/tags/9.2.0.tar.gz
https://repo1.maven.org/maven2/org/openapitools/openapi-generator-cli/7.20.0/openapi-generator-cli-7.20.0.jar
https://repo1.maven.org/maven2/org/openapitools/openapi-generator-cli/7.28.0/openapi-generator-cli-7.28.0.jar
EOF
