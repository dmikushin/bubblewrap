#!/usr/bin/env python3
"""Start a command in a background sandbox and decide when to wait for it.

bwrap.spawn() returns as soon as the sandbox exists; nothing in the API
blocks unless you ask it to. That is what makes long-running sandboxes
usable from a program that has other work to do.
"""

import bwrap

from common import host_rootfs

options = host_rootfs()
sandbox = bwrap.spawn(["/bin/sh", "-c", "sleep 2; echo done; exit 3"],
                      options=options)

print("supervisor pid:", sandbox.pid)
print("poll() right after spawn:", sandbox.poll())
print("wait(timeout=0.2):", sandbox.wait(timeout=0.2))
print("wait():", sandbox.wait())
print("poll() once it is gone:", sandbox.poll())
