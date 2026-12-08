#!/usr/bin/env python3
"""Run a shell script in a background sandbox that shares one writable
directory with the host, and collect what the script wrote.

The sandbox has no other way to leave anything behind: it sees the host
system read-only, and its /tmp is private and disappears with it.
"""

import os

import bwrap

from common import host_rootfs, scratch_dir, shared_directory

workspace = scratch_dir("bwrap-script-")

options = host_rootfs()
shared_directory(options, workspace)

script = """
set -e
echo "hello from the sandbox" > out.txt
pwd >> out.txt
id -un >> out.txt
"""

sandbox = bwrap.run_script(script, options=options)
print("exit status:", sandbox.wait())

with open(os.path.join(workspace, "out.txt")) as output:
    print(output.read(), end="")

print("workspace on the host:", workspace)
