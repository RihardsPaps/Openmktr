#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Identical CLI and release checks, with independent validated image inputs.
set -eu
image=${1:?Supply the validated base image}
docker run --rm --network none "$image" python tests/migration.py
docker build --build-arg "BASE_IMAGE=$image" -f validation/incremental/Dockerfile \
    -t openmktr-incremental .
docker run --rm --network none --entrypoint python openmktr-incremental \
    validation/incremental/make_interop.py
mkdir -p incremental-evidence
docker run --rm --network none -v "$PWD/incremental-evidence:/evidence" \
    --entrypoint python openmktr-incremental validation/incremental/gate.py \
    --archive /evidence/qualification.tar.gz
