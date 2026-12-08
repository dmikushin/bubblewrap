# Examples

Working programs against the Python bindings of libbwrap. They are run as
part of the test suite, so they are known to work against the tree they
live in.

Build the module first, then run an example with the build tree on the
module path:

```
cmake -S . -B _build -G Ninja
cmake --build _build
PYTHONPATH=_build/python python3 examples/01_background_command.py
```

| Example | What it shows |
| --- | --- |
| `01_background_command.py` | `spawn()` returns immediately; `poll()` and `wait(timeout)` let you decide when to block |
| `02_script_in_workspace.py` | `run_script()` in a sandbox whose only writable path is a directory shared with the host |
| `03_offline_build.py` | running an untrusted build with no network and no write access to the host |
| `04_interactive_ssh.py` | `interactive()`: the init process of the sandbox is the SSH server, reachable on the host loopback |
| `05_command_line_options.py` | describing a sandbox with bwrap's own command line syntax via `parse_argv()` |
| `docker-image.sh` | booting a sandbox from the layers of a locally pulled Docker image, with a writable layer that survives it |

`common.py` holds the two helpers the examples share: `host_rootfs()` for
the usual starting point (host read-only, private `/tmp`, `/proc`, `/dev`)
and `scratch_dir()` for directories an example shares with its sandbox.

The interactive example needs `ssh-keygen` and, to connect, an `ssh`
client; it skips itself when they are missing. The SSH support itself is
built when the vendored Dropbear is enabled (`-DBWRAP_SSH=OFF` turns it
off, and the example then skips as well).
