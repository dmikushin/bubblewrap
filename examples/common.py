"""Helpers shared by the libbwrap examples."""

import os
import tempfile

import bwrap

# The directories of the host system a sandbox gets to see. Everything else
# is missing inside the sandbox, which is the point: the root of a sandbox
# is an empty tmpfs, so a program in it can only reach what we bind.
HOST_DIRECTORIES = ("/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc")


def host_rootfs():
    """The starting point of most sandboxes: the parts of the host system
    listed above, read-only, plus a private /tmp, /proc and /dev.

    The third argument of bind(), ro_bind() and dev_bind() is the "try"
    flag, which skips the mount when the source does not exist; it has to
    be passed positionally, because try is a Python keyword.
    """
    options = bwrap.Options()
    for path in HOST_DIRECTORIES:
        options.ro_bind(path, path, True)
    options.proc("/proc")
    options.dev("/dev")
    options.tmpfs("/tmp")
    return options


def shared_directory(options, host_dir, path="/workspace"):
    """Give the sandbox a writable directory of the host at path, and make
    it the working directory of the sandbox."""
    options.dir(path)
    options.bind(host_dir, path)
    options.set_chdir(path)


def scratch_dir(prefix):
    """A directory for the files an example shares with its sandbox.

    Never /tmp: the examples run sandboxes that mount their own /tmp, and a
    directory under /tmp would be hidden inside them.
    """
    base = os.environ.get("BWRAP_EXAMPLE_SCRATCH")
    if base is None:
        base = os.path.join(os.path.expanduser("~"), "scratch")
    os.makedirs(base, exist_ok=True)
    return tempfile.mkdtemp(prefix=prefix, dir=base)
