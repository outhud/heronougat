#!/bin/bash
# docker/run.sh CMD... : run CMD in the 7.1 build container with aosp/ at /aosp.
HERE=$(cd "$(dirname "$0")/.." && pwd)
exec docker run --rm -u "$(id -u):$(id -g)" -v "$(readlink -f "${AOSP:?set AOSP to the android-7.1.2_r39 tree}"):/aosp" -w /aosp \
  -e ALLOW_MISSING_DEPENDENCIES=true -e ART_BUILD_TARGET_DEBUG=false \
  -e ART_BUILD_HOST_DEBUG=false -e WITH_DEXPREOPT=false \
  hero-art-build:16.04 bash -c "$*"
