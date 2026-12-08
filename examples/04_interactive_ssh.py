#!/usr/bin/env python3
"""Start an interactive sandbox and reach it over ssh.

The init process of the sandbox is the SSH server itself, so there is no
daemon to keep track of: the sandbox lives exactly as long as that process,
and terminate() takes everything down with it. The login user is the user
running this script, and the key below is authorized for it.

The workspace is yours: it is the one directory the sandbox can write to,
and nothing else is left on the host when the sandbox is gone.
"""

import os
import pwd
import shutil
import subprocess
import sys

import bwrap

from common import scratch_dir

if not hasattr(bwrap, "interactive"):
    print("SKIP: this build has no SSH support (BWRAP_SSH=OFF)")
    sys.exit(0)

if shutil.which("ssh-keygen") is None:
    print("SKIP: ssh-keygen is not installed")
    sys.exit(0)

keys = scratch_dir("bwrap-keys-")
client_key = os.path.join(keys, "client")
subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", client_key],
               check=True)
with open(client_key + ".pub") as public_key_file:
    public_key = public_key_file.read().strip()

workspace = scratch_dir("bwrap-interactive-")
sandbox = bwrap.interactive(public_key, workspace)

print("supervisor pid:", sandbox.pid)
print("ssh port on the host loopback:", sandbox.port)
print("workspace inside the sandbox is ~/work:", sandbox.workspace)
print("host key to pin:", sandbox.host_public_key)

if not sandbox.wait_ready(timeout=30):
    print("the sandbox never started accepting connections")
    sandbox.terminate()
    sandbox.wait(timeout=10)
    sys.exit(1)

print("ready: the SSH server accepts connections")

if shutil.which("ssh") is None:
    print("SKIP: no ssh client to connect with")
else:
    user = pwd.getpwuid(os.getuid()).pw_name
    known_hosts = os.path.join(keys, "known_hosts")
    with open(known_hosts, "w") as hosts:
        hosts.write("[127.0.0.1]:%d %s\n" % (sandbox.port,
                                              sandbox.host_public_key))

    result = subprocess.run(
        ["ssh", "-i", client_key,
         "-o", "StrictHostKeyChecking=yes",
         "-o", "UserKnownHostsFile=" + known_hosts,
         "-p", str(sandbox.port),
         f"{user}@127.0.0.1",
         'echo "connected as $(id -un)"; '
         'echo "pid 1 is: $(tr "\\0" " " < /proc/1/cmdline)"; '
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
