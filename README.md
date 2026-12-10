# Bubblewrap

Bubblewrap lets you run a command in a custom Linux sandbox without root.
Choose what the command can see and access, and describe the same setup
on the command line, in YAML, or from Python. Use a local Docker image as
the sandbox's filesystem directly, without exporting or converting it.


## User namespaces

There is an effort in the Linux kernel called
[user namespaces](https://www.google.com/search?q=user+namespaces+site%3Ahttps%3A%2F%2Flwn.net)
which attempts to allow unprivileged users to use container features.
While significant progress has been made, there are
[still concerns](https://lwn.net/Articles/673597/) about it, and
it is not available to unprivileged users in several production distributions
such as CentOS/Red Hat Enterprise Linux 7, Debian Jessie, etc.

See for example
[CVE-2016-3135](https://cve.mitre.org/cgi-bin/cvename.cgi?name=CVE-2016-3135)
which is a local root vulnerability introduced by userns.
[This March 2016 post](https://lkml.org/lkml/2016/3/9/555) has some
more discussion.

Bubblewrap could be viewed as setuid implementation of a *subset* of
user namespaces.  Emphasis on subset - specifically relevant to the
above CVE, bubblewrap does not allow control over iptables.

The original bubblewrap code existed before user namespaces - it inherits code from
[xdg-app helper](https://cgit.freedesktop.org/xdg-app/xdg-app/tree/common/xdg-app-helper.c?id=4c3bf179e2e4a2a298cd1db1d045adaf3f564532)
which in turn distantly derives from
[linux-user-chroot](https://git.gnome.org/browse/linux-user-chroot).


## Sandbox security

bubblewrap is a tool for constructing sandbox environments.
bubblewrap is not a complete, ready-made sandbox with a specific security
policy.

Some of bubblewrap's use-cases want a security boundary between the sandbox
and the real system; other use-cases want the ability to change the layout of
the filesystem for processes inside the sandbox, but do not aim to be a
security boundary.
As a result, the level of protection between the sandboxed processes and
the host system is entirely determined by the arguments passed to
bubblewrap.

Whatever program constructs the command-line arguments for bubblewrap
(often a larger framework like Flatpak, libgnome-desktop, sandwine
or an ad-hoc script) is responsible for defining its own security model,
and choosing appropriate bubblewrap command-line arguments to implement
that security model.


## Installation

bubblewrap is available in the package repositories of the most Linux distributions
and can be installed from there.

If you need to build bubblewrap from source, you can do this with CMake:

```
cmake -S . -B _builddir
cmake --build _builddir
sudo cmake --install _builddir
```


## Installing the Python bindings

The Python package is built and installed with pip, from a wheel that
carries the extension and the programs it needs:

```
pip install .
```

The wheel installs `bwrap` as a package: `bwrap/_bwrap.so` is the extension
and `bwrap/libexec` holds `bwrap-ssh-init`, `dropbearkey` and
`bwrap-docker-broker`, which the package finds next to itself. A system
install with `cmake --install` puts the package into Python's site
directory and those programs into `libexec/bwrap`.


## Usage

### Running from the command line

Bubblewrap starts with an empty filesystem. Use options to add mounts and
configure the sandbox, then put the command after `--`:

```sh
bwrap \
    --ro-bind /usr /usr \
    --ro-bind-try /bin /bin \
    --ro-bind-try /lib /lib \
    --ro-bind-try /lib64 /lib64 \
    -- /bin/sh -c 'echo hello from bwrap'
```

See the [shell demo](./demos/bubblewrap-shell.sh) for a more complete setup.

### Running from a YAML configuration

Pass a single `.yml` or `.yaml` file instead of command-line options:

```sh
bwrap examples/config.yml
```

The file contains one mapping with a required `command` and an optional
`options` list. The optional top-level `from` key selects the filesystem source.
`from: host` is equivalent to omitting it: Bubblewrap starts with an empty root
and mounts only the paths you specify. On the command line, this is `--from host`.

Each option is a one-entry mapping: use the long option name
without `--` as the key, and its arguments as a list (`[]` for a flag).
Operations are applied in list order, including repeated options. `command`
is a nonempty argument vector, not a shell expression. Paths resolve relative
to the current working directory, just as on the command line.

For instance, `- setenv: [GREETING, 'hello from bwrap']` is equivalent to
`--setenv GREETING 'hello from bwrap'`. An operation must supply all its own
arguments. `help`, `version` and `args` are CLI controls, not YAML operations.
Options that take a file descriptor refer to an open descriptor in the calling
process. CLI options are not merged with the file. To execute a program named
`program.yml`, use `bwrap -- ./program.yml`.

### Booting from a Docker image

A sandbox can use the layers of a locally pulled Docker image as its root
file system, exactly as they are stored - nothing is extracted, converted or
copied:

```
docker pull ubuntu:24.04
bwrap --from docker://ubuntu:24.04 -- /bin/sh -c 'cat /etc/os-release'
```

The image has to be present locally; if it is not, bwrap says so instead of
trying to fetch it. The layers are read through the Docker daemon, which the
user running bwrap must already be able to use (the `docker` group), so
bwrap itself stays unprivileged.

By default the writable layer lives on a tmpfs and disappears with the
sandbox. `--writable DIR` keeps it in an absolute directory on the host so
another sandbox can reuse it. This option requires an image source.

```sh
bwrap --from docker://ubuntu:24.04 --writable /var/tmp/mybox -- /bin/sh
```

The same source and writable directory can be set at the top level of a YAML file:

```yaml
from: docker://ubuntu:24.04
writable: /var/tmp/mybox
command: [/bin/sh]
```

Everything else works as usual: binds, `--tmpfs`, `--proc`, `--dev` and the
rest are applied on top of the image. Inside an unprivileged sandbox the
files of the image belong to root and appear as the overflow user, so
setuid binaries of the image do not work.

### Using the Python bindings

In Python, pass the decoded mapping directly, without an intermediate file:

```python
import bwrap

sandbox = bwrap.spawn_config({
    "options": [{"ro-bind-try": [path, path]}
                for path in ("/usr", "/lib", "/lib64")],
    "command": ["/usr/bin/true"],
})
status = sandbox.wait()
```

Pass argument values as strings in a decoded mapping. In a YAML file shared
with a Python caller, quote values that a YAML decoder might turn into numbers,
booleans or nulls. The CLI uses libyaml to decode the file; the Python API does
not require a YAML library. `spawn_config()` uses the same sandbox options
as YAML, including the top-level `from` and `writable` keys.
`from: docker://REF` requires Docker support. Python also creates a PID
namespace and ties the sandbox to its supervisor so the returned `Sandbox`
can manage its lifetime.

Launchers can call `bwrap.parse_config(mapping)` before deciding what to
run. It returns a new mapping with ordered `options` and preserves any
explicit `from`, `writable`, and `command` keys. It checks syntax and
argument counts without applying options,
accessing paths or file descriptors, contacting Docker, or starting a
sandbox. A launcher can leave `command` out, authorize the returned
operations, add its own operations and command, and pass the result to
`spawn_config()`. Syntax validation does not authorize any operation;
checks that require sandbox state or external resources belong to the
application stage.


## Sandboxing

The goal of bubblewrap is to run an application in a sandbox, where it
has restricted access to parts of the operating system or user data
such as the home directory.

bubblewrap always creates a new mount namespace, and the user can specify
exactly what parts of the filesystem should be visible in the sandbox.
Any such directories you specify mounted `nodev` by default, and can be made readonly.

Additionally you can use these kernel features:

User namespaces ([CLONE_NEWUSER](http://linux.die.net/man/2/clone)): This hides all but the current uid and gid from the
sandbox. You can also change what the value of uid/gid should be in the sandbox.

IPC namespaces ([CLONE_NEWIPC](http://linux.die.net/man/2/clone)): The sandbox will get its own copy of all the
different forms of IPCs, like SysV shared memory and semaphores.

PID namespaces ([CLONE_NEWPID](http://linux.die.net/man/2/clone)): The sandbox will not see any processes outside the sandbox. Additionally, bubblewrap will run a trivial pid1 inside your container to handle the requirements of reaping children in the sandbox. This avoids what is known now as the [Docker pid 1 problem](https://blog.phusion.nl/2015/01/20/docker-and-the-pid-1-zombie-reaping-problem/).


Network namespaces ([CLONE_NEWNET](http://linux.die.net/man/2/clone)): The sandbox will not see the network. Instead it will have its own network namespace with only a loopback device.

UTS namespace ([CLONE_NEWUTS](http://linux.die.net/man/2/clone)): The sandbox will have its own hostname.

Seccomp filters: You can pass in seccomp filters that limit which syscalls can be done in the sandbox. For more information, see [Seccomp](https://en.wikipedia.org/wiki/Seccomp).

If you are not filtering out `TIOCSTI` commands using seccomp filters,
argument `--new-session` is needed to protect against out-of-sandbox
command execution
(see [CVE-2017-5226](https://github.com/containers/bubblewrap/issues/142)).


## What's with the name?!

The name bubblewrap was chosen to convey that this
tool runs as the parent of the application (so wraps it in some sense) and creates
a protective layer (the sandbox) around it.

![](bubblewrap.jpg)

(Bubblewrap cat by [dancing_stupidity](https://www.flickr.com/photos/27549668@N03/))
