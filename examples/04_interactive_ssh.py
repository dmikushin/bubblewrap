#!/usr/bin/env python3
"""Start an interactive sandbox and reach it over ssh.

The init process of the sandbox is the SSH server itself, so there is no
daemon to keep track of: the sandbox lives exactly as long as that process,
and terminate() takes everything down with it.

No key is passed here, so the sandbox generates a throw-away client key in
the workspace and hands back a ready-made command line. That is meant for
tests and quick experiments - the private key sits in the workspace next to
the sandbox, so it is not a security boundary. Pass your own public key as
the first argument to interactive() when it is one.
"""

import os
import shutil
import subprocess
import sys

import bwrap

from common import scratch_dir

if not hasattr(bwrap, "interactive"):
    print("SKIP: this build has no SSH support (BWRAP_SSH=OFF)")
    sys.exit(0)

workspace = scratch_dir("bwrap-interactive-")

try:
    sandbox = bwrap.interactive(None, workspace)
except OSError as error:
    print("SKIP:", error)
    shutil.rmtree(workspace, ignore_errors=True)
    sys.exit(0)

print("supervisor pid:", sandbox.pid)
print("ssh port on the host loopback:", sandbox.port)
print("workspace inside the sandbox is ~/work:", sandbox.workspace)
print("host key to pin:", sandbox.host_public_key)

if not sandbox.wait_ready(timeout=30):
    print("the sandbox never started accepting connections")
    sandbox.terminate()
    sandbox.wait(timeout=10)
    shutil.rmtree(workspace, ignore_errors=True)
    sys.exit(1)

print("ready: the SSH server accepts connections")
print("connect with:", sandbox.connect_command)

if shutil.which("ssh") is None:
    print("SKIP: no ssh client to connect with")
else:
    result = subprocess.run(
        sandbox.connect_command.split() + [
            'echo "connected as $(id -un)"; '
            'echo "pid 1 is: $(tr \\0 \\  < /proc/1/cmdline)"; '
            'echo "written from the sandbox" > ~/work/from-ssh.txt'],
        capture_output=True, text=True)
    print("ssh exit status:", result.returncode)
    print(result.stdout.strip())
    if result.returncode != 0:
        print(result.stderr.strip())

sandbox.terminate()
print("sandbox exit status after terminate():", sandbox.wait(timeout=10))
print("files the session left in the workspace:",
      sorted(os.listdir(workspace)))

# The workspace and the generated key were ours; nothing stays behind.
shutil.rmtree(workspace, ignore_errors=True)
