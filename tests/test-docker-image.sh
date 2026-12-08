#!/bin/sh
# Boots a sandbox from the layers of a local Docker image and checks that it
# reports the same system as the image itself.
#
# usage: test-docker-image.sh /path/to/bwrap [image]

set -eu

BWRAP=${1:?the path of bwrap is required}
IMAGE=${2:-${BWRAP_TEST_IMAGE:-ubuntu:24.04}}

# 77 is what ctest is told to treat as "skipped"; anything else is a result.
SKIP=77

if ! command -v docker >/dev/null 2>&1; then
    echo "SKIP: docker is not installed"
    exit $SKIP
fi

if ! docker version >/dev/null 2>&1; then
    echo "SKIP: the Docker daemon is not reachable"
    exit $SKIP
fi

# The image is the one that was asked for: booting some other image that
# happens to be around would test nothing.
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "SKIP: $IMAGE is not present locally"
    exit $SKIP
fi

if ! docker run --rm --entrypoint /bin/sh "$IMAGE" -c 'cat /etc/os-release' >/dev/null 2>&1; then
    echo "SKIP: $IMAGE has no /etc/os-release to compare"
    exit $SKIP
fi

# An explicit PATH, because the sandbox inherits the caller's and an image
# that keeps its tools in /bin would otherwise look like it lost them.
PATH_IN_IMAGE=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

expected=$(docker run --rm --entrypoint /bin/sh "$IMAGE" -c "PATH=$PATH_IN_IMAGE cat /etc/os-release")
actual=$("$BWRAP" --docker-image "$IMAGE" -- /bin/sh -c "PATH=$PATH_IN_IMAGE cat /etc/os-release")

if [ "$expected" != "$actual" ]; then
    echo "not ok - the sandbox does not report the same system as $IMAGE"
    printf '%s\n' "$expected" > /var/tmp/bwrap-expected.$$
    printf '%s\n' "$actual" > /var/tmp/bwrap-actual.$$
    diff /var/tmp/bwrap-expected.$$ /var/tmp/bwrap-actual.$$ || true
    rm -f /var/tmp/bwrap-expected.$$ /var/tmp/bwrap-actual.$$
    exit 1
fi

echo "ok - $IMAGE boots from its layers and reports the same /etc/os-release"
