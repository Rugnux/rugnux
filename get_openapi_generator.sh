#!/bin/bash
# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only

# usage: get_openapi_generator.sh <version> <output jar>
# Downloads openapi-generator-cli from Maven Central, or its mirror, and accepts it only with the SHA-256 recorded here.
# Maven Central publishes MD5, SHA-1 and a PGP signature beside the jar, but no SHA-256: for a new version,
# compute it from a download whose SHA-1 matches the published .jar.sha1, and add a line below.

set -e

VERSION=$1
OUT=$2

case "$VERSION" in
    7.28.0) SHA256=5790e99b92fb0d3c423aebe524222fbb7b835e7088bafcc4f241f93f73845b00 ;;
    *) echo "get_openapi_generator.sh: no SHA-256 recorded for version '$VERSION'" >&2; exit 1 ;;
esac

# A jar that is already there and right is kept
if [ -f "$OUT" ] && echo "$SHA256  $OUT" | sha256sum -c --status -; then
    exit 0
fi

# Maven Central refuses a download now and then (429), above all from the shared addresses of CI machines:
# then from Google's mirror of it
JAR=org/openapitools/openapi-generator-cli/${VERSION}/openapi-generator-cli-${VERSION}.jar
wget --tries=3 --retry-on-http-error=429,502,503 https://repo1.maven.org/maven2/$JAR -O "$OUT" ||
    wget --tries=10 --retry-on-http-error=429,502,503 https://maven-central.storage-download.googleapis.com/maven2/$JAR -O "$OUT"

if ! echo "$SHA256  $OUT" | sha256sum -c --status -; then
    echo "get_openapi_generator.sh: $OUT does not have the SHA-256 recorded for version $VERSION - removed" >&2
    rm -f "$OUT"
    exit 1
fi
