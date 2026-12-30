#!/bin/bash
# SPDX-FileCopyrightText: 2024 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only

# usage: gen_python_client.sh [sync|async] - one client, or both without an argument.
# CI builds them in separate steps, so a failing async build never holds back the sync client.

set -e

# SET_TAGS_FOR_ALL_OPERATIONS: the tags of the YAML group the API page. The client keeps all operations in one class

mkdir -p dist

VERSION=$(<VERSION)

bash get_openapi_generator.sh 7.28.0 openapi-generator-cli.jar

if [ "$1" != "async" ]; then
java -jar openapi-generator-cli.jar generate -i broker/jfjoch_api.yaml -o python-client/ -g python --openapi-normalizer SET_TAGS_FOR_ALL_OPERATIONS=default --git-host=gitea.psi.ch --git-repo-id jungfraujoch --git-user-id mx --additional-properties=packageName=jfjoch_client,packageVersion=$VERSION
cd python-client
sed -i s/"NAME = \"jfjoch-client\""/"NAME = \"jfjoch_client\""/ setup.py
python3 setup.py sdist bdist_wheel
mv dist/* ../dist
cd ..
fi

if [ "$1" != "sync" ]; then
# The asyncio client (jfjoch-client-async, import jfjoch_client_async): the same YAML through the
# python generator's httpx2 library. httpx2 is Pydantic's maintained continuation of httpx.
rm -rf python-client-async
java -jar openapi-generator-cli.jar generate -i broker/jfjoch_api.yaml -o python-client-async/ -g python --openapi-normalizer SET_TAGS_FOR_ALL_OPERATIONS=default --library httpx2 --git-host=gitea.psi.ch --git-repo-id jungfraujoch --git-user-id mx --additional-properties=packageName=jfjoch_client_async,projectName=jfjoch-client-async,packageVersion=$VERSION
cd python-client-async
python3 setup.py sdist bdist_wheel
mv dist/* ../dist
cd ..
fi
