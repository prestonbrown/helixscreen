#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds docker/Dockerfile.IMAGE as helixscreen/toolchain-IMAGE for a CI job,
# reading the layer cache from the public registry package
# ghcr.io/prestonbrown/helixscreen-toolchain-cache.
#
#   scripts/ci/toolchain_image.sh IMAGE            read the cache
#   TOOLCHAIN_CACHE_WRITE=1 scripts/ci/toolchain_image.sh IMAGE
#                                                  read it, then refresh it
#
# One cache tag per image and line: IMAGE-1.1. The release/1.1 Dockerfiles
# build OpenSSL 1.1.1 where main's build 3.5, so the two lines keep separate
# tags and a write on one never replaces the other's layers. A cache that is
# missing or unreachable is logged and skipped, so the image is built from its
# Dockerfile.
#
# Only a manual run of this repository's own release/1.1 branch writes
# the cache (TOOLCHAIN_WRITE_REF). A tag, a pull request, a fork or any other
# branch only reads it: whatever is in the cache ends up in every release
# image. The caller logs in to ghcr.io with `packages: write` only on the jobs
# that set TOOLCHAIN_CACHE_WRITE=1; a refused write is logged and the image
# still builds. A failed cache export warns and never fails the build, except
# where TOOLCHAIN_CACHE_REQUIRED=1 (a job that only exists to refresh it).
set -uo pipefail

TOOLCHAIN_WRITE_REF=refs/heads/release/1.1
TOOLCHAIN_TAG_SUFFIX=-1.1
TOOLCHAIN_CACHE_REPO=ghcr.io/prestonbrown/helixscreen-toolchain-cache
SOURCE_URL=https://github.com/prestonbrown/helixscreen

image=${1:?usage: toolchain_image.sh IMAGE}
ref="$TOOLCHAIN_CACHE_REPO:$image$TOOLCHAIN_TAG_SUFFIX"

log() { echo "$(date -u +%H:%M:%S) toolchain_image: $*"; }

from=()
if timeout 60 docker buildx imagetools inspect "$ref" >/dev/null 2>&1; then
    from=(--cache-from "type=registry,ref=$ref")
else
    log "registry cache $ref is missing or unreachable: building $image without it"
fi

build=(docker buildx build --load -t "helixscreen/toolchain-$image" -f "docker/Dockerfile.$image")
if ! "${build[@]}" "${from[@]}" docker/; then
    [ "${#from[@]}" -gt 0 ] || exit 1
    log "build with registry cache $ref failed: building $image once more without it"
    from=()
    "${build[@]}" docker/ || exit $?
fi

[ "${TOOLCHAIN_CACHE_WRITE:-0}" = 1 ] || exit 0

if [ "${GITHUB_REF:-}" != "$TOOLCHAIN_WRITE_REF" ] ||
   [ "${GITHUB_REPOSITORY:-}" != prestonbrown/helixscreen ] ||
   { [ "${GITHUB_EVENT_NAME:-}" != schedule ] && [ "${GITHUB_EVENT_NAME:-}" != workflow_dispatch ]; }; then
    log "not writing $ref from ${GITHUB_REF:-?} (${GITHUB_EVENT_NAME:-?}): only $TOOLCHAIN_WRITE_REF refreshes the cache"
    exit 0
fi

# The layers are in the builder's own cache from the build above, so this
# export runs no step again; it only pushes.
if docker buildx build "${from[@]}" --output type=cacheonly -f "docker/Dockerfile.$image" \
    --label "org.opencontainers.image.source=$SOURCE_URL" \
    --cache-to "type=registry,ref=$ref,mode=max,image-manifest=true,oci-mediatypes=true" docker/; then
    log "refreshed $ref"
else
    log "could not write $ref; the image was built and the next run builds it again"
    # A job whose whole purpose is the write (TOOLCHAIN_CACHE_REQUIRED=1) fails;
    # any other job warns.
    [ "${TOOLCHAIN_CACHE_REQUIRED:-0}" = 1 ] && exit 1
    echo "::warning::toolchain cache $ref was not refreshed"
fi
exit 0
