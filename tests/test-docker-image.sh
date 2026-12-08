#!/bin/sh
# Boots a sandbox from the layers of a local Docker image and checks that it
# reports the same system as the image itself.
#
# usage: test-docker-image.sh /path/to/bwrap [image]

set -eu

BWRAP=${1:?the path of bwrap is required}
IMAGE=${2:-${BWRAP_TEST_IMAGE:-ubuntu:24.04}}

if ! command -v docker >/dev/null 2>&1; then
    echo "SKIP: docker is not installed"
    exit 0
fi

if ! docker version >/dev/null 2>&1; then
    echo "SKIP: the Docker daemon is not reachable"
    exit 0
fi

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    IMAGE=$(docker images --format '{{.Repository}}:{{.Tag}}' | head -n 1)
    if [ -z "$IMAGE" ]; then
        echo "SKIP: no local image to boot"
        exit 0
    fi
    echo "# using $IMAGE instead"
fi

if ! docker run --rm "$IMAGE" cat /etc/os-release >/dev/null 2>&1; then
    echo "SKIP: $IMAGE has no /etc/os-release to compare"
    exit 0
fi

expected=$(docker run --rm "$IMAGE" cat /etc/os-release)
actual=$("$BWRAP" --docker-image "$IMAGE" -- /bin/sh -c 'cat /etc/os-release')

if [ "$expected" != "$actual" ]; then
    echo "not ok - the sandbox does not report the same system as $IMAGE"
    printf '%s\n' "$expected" > /var/tmp/bwrap-expected.$$
    printf '%s\n' "$actual" > /var/tmp/bwrap-actual.$$
    diff /var/tmp/bwrap-expected.$$ /var/tmp/bwrap-actual.$$ || true
    rm -f /var/tmp/bwrap-expected.$$ /var/tmp/bwrap-actual.$$
    exit 1
fi

echo "ok - $IMAGE boots from its layers and reports the same /etc/os-release"
