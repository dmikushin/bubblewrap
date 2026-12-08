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
import subprocess
import sys

import bwrap

from common import scratch_dir

# 77 is what ctest is told to treat as "skipped". Only the reasons below
# skip; anything else is a failure, so that a broken broker cannot hide.
SKIP = 77

if not hasattr(bwrap, "docker_image"):
    print("SKIP: this build has no Docker support")
    sys.exit(SKIP)

if shutil.which("docker") is None:
    print("SKIP: docker is not installed")
    sys.exit(SKIP)

if subprocess.run(["docker", "version"], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL).returncode != 0:
    print("SKIP: the Docker daemon is not reachable")
    sys.exit(SKIP)

image = "ubuntu:24.04"

if subprocess.run(["docker", "image", "inspect", image], stdout=subprocess.DEVNULL,
                  stderr=subprocess.DEVNULL).returncode != 0:
    print("SKIP: %s is not present locally; pull it first" % image)
    sys.exit(SKIP)

workspace = scratch_dir("bwrap-image-")

sandbox = bwrap.docker_image(
    image,
    ["/bin/sh", "-c",
     'PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin; '
     'echo "inside the image:"; cat /etc/os-release | head -2; '
     'echo "user: $(id -un)"; echo hello > /workspace/from-sandbox'],
    workspace=workspace)

print("supervisor pid:", sandbox.pid)
print("the sandbox is running in the background:", sandbox.poll() is None)
print("exit status:", sandbox.wait(timeout=120))

import os  # noqa: E402  (only needed once the sandbox has run)

print("workspace on the host:", workspace)
print("files the sandbox left there:", sorted(os.listdir(workspace)))
shutil.rmtree(workspace, ignore_errors=True)
