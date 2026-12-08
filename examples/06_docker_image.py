#!/usr/bin/env python3
"""Boot a sandbox from the layers of a locally pulled Docker image.

The image is used exactly as containerd stores it: no tar, no extraction, no
copy. The image has to be present locally - `docker pull ubuntu:24.04` - and
the user has to be able to use the Docker daemon, which is what reads the
layers; bwrap itself stays unprivileged.

    sandbox = bwrap.docker_image("ubuntu:24.04", ["/bin/sh", "-c", "id -un"])
    sandbox.wait()
"""

import shutil
import sys

import bwrap

from common import scratch_dir

if not hasattr(bwrap, "docker_image"):
    print("SKIP: this build has no Docker support")
    sys.exit(0)

if shutil.which("docker") is None:
    print("SKIP: docker is not installed")
    sys.exit(0)

image = "ubuntu:24.04"
workspace = scratch_dir("bwrap-image-")

try:
    sandbox = bwrap.docker_image(
        image,
        ["/bin/sh", "-c",
         'echo "inside the image:"; cat /etc/os-release | head -2; '
         'echo "user: $(id -un)"; echo hello > /workspace/from-sandbox'],
        workspace=workspace)
except (ValueError, OSError) as error:
    # No daemon, no access to it, or the image is not pulled yet: the
    # message says which, and there is nothing to fall back to.
    print("SKIP:", error)
    shutil.rmtree(workspace, ignore_errors=True)
    sys.exit(0)

print("supervisor pid:", sandbox.pid)
print("the sandbox is running in the background:", sandbox.poll() is None)
print("exit status:", sandbox.wait(timeout=120))

import os  # noqa: E402  (only needed once the sandbox has run)

print("workspace on the host:", workspace)
print("files the sandbox left there:", sorted(os.listdir(workspace)))
shutil.rmtree(workspace, ignore_errors=True)
