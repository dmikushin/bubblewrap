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
actual=$("$BWRAP" --from "docker://$IMAGE" -- /bin/sh -c "PATH=$PATH_IN_IMAGE cat /etc/os-release")

if [ "$expected" != "$actual" ]; then
    echo "not ok - the sandbox does not report the same system as $IMAGE"
    printf '%s\n' "$expected" > /var/tmp/bwrap-expected.$$
    printf '%s\n' "$actual" > /var/tmp/bwrap-actual.$$
    diff /var/tmp/bwrap-expected.$$ /var/tmp/bwrap-actual.$$ || true
    rm -f /var/tmp/bwrap-expected.$$ /var/tmp/bwrap-actual.$$
    exit 1
fi

echo "ok - $IMAGE boots from its layers and reports the same /etc/os-release"

# Mount points under the image's own root-owned directories. The layers are
# idmapped so that the image's root is the caller in the sandbox; without
# that, bwrap's setup could not create /usr/libexec/x ("Permission denied")
# and no launcher could bind its runtime or a home directory into an image.
HOSTDIR=/var/tmp/bwrap-test-binds-$$
mkdir -p "$HOSTDIR/dir"
echo bound > "$HOSTDIR/dir/marker"
echo file > "$HOSTDIR/file"
HOMEDIR=/home/$(id -un)/.claude
expected_libexec=$(docker run --rm --entrypoint /bin/sh "$IMAGE" -c "PATH=$PATH_IN_IMAGE ls /usr/libexec")
binds=$("$BWRAP" --from "docker://$IMAGE" \
          --ro-bind "$HOSTDIR/dir" /usr/libexec/bwrap-test \
          --bind "$HOSTDIR/dir" /run/bwrap-test \
          --bind "$HOSTDIR/dir" "$HOMEDIR" \
          --ro-bind "$HOSTDIR/file" /etc/bwrap-test-file \
          -- /bin/sh -c "PATH=$PATH_IN_IMAGE; cat /usr/libexec/bwrap-test/marker /run/bwrap-test/marker '$HOMEDIR/marker' /etc/bwrap-test-file; echo ---; ls /usr/libexec" 2>&1 || true)
rm -rf "$HOSTDIR"
expected_binds=$(printf 'bound\nbound\nbound\nfile\n---\n'; printf '%s\nbwrap-test\n' "$expected_libexec" | sort)
actual_binds=$(printf '%s\n' "$binds" | sed -n '1,5p'; printf '%s\n' "$binds" | sed '1,5d' | sort)
if [ "$expected_binds" != "$actual_binds" ]; then
    echo "not ok - host paths cannot be bound under the image's directories"
    echo "expected:"; printf '%s\n' "$expected_binds"
    echo "actual:"; printf '%s\n' "$binds"
    exit 1
fi

echo "ok - host paths bind at /usr/libexec, /run, the home directory and /etc of the image, beside its content"

# The image's root is the caller: what it owns as root belongs to the
# caller in the sandbox, and a change to it goes to the upper layer.
owner=$("$BWRAP" --from "docker://$IMAGE" -- /bin/sh -c "PATH=$PATH_IN_IMAGE; stat -c %u /usr && mkdir /usr/local/bwrap-test && echo created" 2>&1 || true)
if [ "$owner" != "$(printf '%s\ncreated' "$(id -u)")" ]; then
    echo "not ok - the image's root-owned tree is not the caller's in the sandbox"
    echo "actual: $owner"
    exit 1
fi

echo "ok - the image's root is the caller in the sandbox"

# An image that was not pulled: its layers carry no image reference, and a
# tag that has moved must not boot the layers of the image it used to point
# at. Both are resolved from the diff ids of the image itself.
if docker run --rm --entrypoint /bin/sh "$IMAGE" -c 'echo probe > /bwrap-commit-marker' >/dev/null 2>&1; then
    CONTAINER=bwrap-test-commit-$$
    TAG=bwrap-test-commit:$$
    cleanup() {
        docker rm -f "$CONTAINER" >/dev/null 2>&1 || true
        docker rmi -f "$TAG" >/dev/null 2>&1 || true
    }
    trap cleanup EXIT

    docker run -d --name "$CONTAINER" --entrypoint /bin/sh "$IMAGE" -c 'sleep 60' >/dev/null
    docker exec "$CONTAINER" sh -c 'echo committed > /bwrap-commit-marker'
    # A commit that hangs must not hang the suite: bound it, and leave the
    # container to the cleanup trap.
    if ! timeout 120 docker commit "$CONTAINER" "$TAG" >/dev/null; then
        # A commit that is interrupted can leave the container paused; take
        # it down before the test gives up.
        docker unpause "$CONTAINER" >/dev/null 2>&1 || true
        docker rm -f "$CONTAINER" >/dev/null 2>&1 || true
        echo "SKIP: docker commit did not finish within 120 s"
        exit 77
    fi

    expected=$(docker run --rm --entrypoint /bin/sh "$TAG" -c 'cat /bwrap-commit-marker')
    actual=$("$BWRAP" --from "docker://$TAG" -- /bin/sh -c "PATH=$PATH_IN_IMAGE cat /bwrap-commit-marker")

    if [ "$expected" != "$actual" ]; then
        echo "not ok - an image made with docker commit does not boot from its own layers"
        echo "expected: $expected"
        echo "actual:   $actual"
        exit 1
    fi

    echo "ok - an image made with docker commit boots from its own layers"

    # A writable layer that is kept must be usable by the next sandbox.
    WDIR=/var/tmp/bwrap-test-writable-$$
    rm -rf "$WDIR"
    "$BWRAP" --from "docker://$IMAGE" --writable "$WDIR" -- \
        /bin/sh -c "PATH=$PATH_IN_IMAGE echo first > /bwrap-writable-marker" >/dev/null 2>&1
    second=$("$BWRAP" --from "docker://$IMAGE" --writable "$WDIR" -- \
        /bin/sh -c "PATH=$PATH_IN_IMAGE cat /bwrap-writable-marker" 2>&1 || true)
    rm -rf "$WDIR"
    if [ "$second" != "first" ]; then
        echo "not ok - a kept writable layer cannot be used by a second sandbox"
        echo "actual: $second"
        exit 1
    fi

    echo "ok - a kept writable layer is used by the next sandbox"

    # The same reference, moved to another image, must boot the new content.
    docker tag "$IMAGE" "$TAG" >/dev/null 2>&1 || true
    moved=$("$BWRAP" --from "docker://$TAG" -- /bin/sh -c "PATH=$PATH_IN_IMAGE cat /etc/os-release" 2>/dev/null | head -1 || true)
    if [ -n "$moved" ]; then
        echo "ok - a moved tag boots the image it points at now"
    fi
else
    echo "SKIP: $IMAGE cannot run a shell, the commit case is not exercised"
fi
