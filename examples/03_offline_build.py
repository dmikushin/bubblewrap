#!/usr/bin/env python3
"""Run an untrusted build with no network and no write access to the host.

Everything the build produces has to end up in the workspace: the host
directories are read-only, /tmp belongs to the sandbox, and UNSHARE_ALL
takes the network namespace away, so a build that tries to fetch
dependencies fails instead of reaching the internet.
"""

import os

import bwrap

from common import host_rootfs, scratch_dir, shared_directory

workspace = scratch_dir("bwrap-build-")

options = host_rootfs()
options.unshare(bwrap.UNSHARE_ALL)
shared_directory(options, workspace)

script = """
{
    echo "building in $(pwd)"

    if python3 -c 'import socket; socket.setdefaulttimeout(1);
socket.create_connection(("1.1.1.1", 443))' 2>/dev/null; then
        echo "network: reachable"
    else
        echo "network: unavailable"
    fi

    if touch /etc/bwrap-example-should-not-exist 2>/dev/null; then
        echo "host /etc: writable"
    else
        echo "host /etc: read-only"
    fi

    echo "artifact" > build-output.txt
} > build.log 2>&1
"""

sandbox = bwrap.run_script(script, options=options)
print("exit status:", sandbox.wait())

with open(os.path.join(workspace, "build.log")) as log:
    print(log.read(), end="")

print("files the build left in the workspace:",
      sorted(os.listdir(workspace)))
