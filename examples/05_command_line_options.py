#!/usr/bin/env python3
"""Describe a sandbox with bwrap's own command line syntax.

Options.parse_argv() takes the same arguments as the bwrap command line
tool, which makes it easy to move an existing bwrap invocation into a
program: the arguments stay readable, and the command to run is still passed
to spawn().
"""

import bwrap

options = bwrap.Options()
options.parse_argv([
    "--ro-bind", "/usr", "/usr",
    "--ro-bind", "/bin", "/bin",
    "--ro-bind", "/etc", "/etc",
    "--ro-bind-try", "/sbin", "/sbin",
    "--ro-bind-try", "/lib", "/lib",
    "--ro-bind-try", "/lib64", "/lib64",
    "--proc", "/proc",
    "--dev", "/dev",
    "--tmpfs", "/tmp",
    "--unshare-net",
    "--unshare-uts",
    "--hostname", "example",
])

sandbox = bwrap.spawn(
    ["/bin/sh", "-c",
     'echo "hostname: $(hostname)"; '
     'echo "network interfaces: $(tail -n +3 /proc/net/dev | wc -l)"'],
    options=options)

print("exit status:", sandbox.wait())
