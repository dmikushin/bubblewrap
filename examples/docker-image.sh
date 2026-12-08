#!/bin/sh
# Boot a sandbox from the layers of a locally pulled Docker image.
#
# The image is used as it is stored: its layers are handed over as mounts and
# combined into the root file system of the sandbox. Nothing is extracted,
# converted or copied, and bwrap itself stays unprivileged - the layers are
# read through the Docker daemon, which the user already has access to.
#
# usage: examples/docker-image.sh [image] [bwrap]

set -eu

IMAGE=${1:-ubuntu:24.04}
BWRAP=${2:-bwrap}

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "$IMAGE is not present locally; fetch it with: docker pull $IMAGE" >&2
    exit 1
fi

echo "== the system of the image, from its layers"
"$BWRAP" --docker-image "$IMAGE" -- /bin/sh -c 'cat /etc/os-release; id -un'

echo
echo "== the host is still reachable through explicit binds"
"$BWRAP" --docker-image "$IMAGE" \
         --ro-bind /etc/hostname /host-hostname \
         -- /bin/sh -c 'cat /host-hostname'

echo
echo "== a writable layer that survives the sandbox"
WORK=${TMPDIR:-/var/tmp}/bwrap-docker-example-$$
mkdir -p "$WORK"
"$BWRAP" --docker-image "$IMAGE" --docker-writable "$WORK" \
         -- /bin/sh -c 'date -u > /stamp'
echo "the sandbox wrote:"
cat "$WORK/upper/stamp"
rm -rf "$WORK"
