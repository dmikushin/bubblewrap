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

The build needs libcap and libyaml (`yaml-0.1` in pkg-config), and
libselinux when SELinux support is enabled.

### Linking libbwrap

`cmake --install` also installs `libbwrap.a`, `libbwrap.so` and
`include/bwrap.h`, for programs that build sandboxes themselves. No
pkg-config or CMake package file is installed, so a consumer links the
dependencies itself:

- libbwrap needs libcap and libyaml: the configuration document reader
  (`bwrap_config_document_parse()`) is part of the library. Link
  `libbwrap.a` with `-lcap -lyaml` (and `-lselinux` for an SELinux build);
  `libbwrap.so` records them itself.
- A consumer that links `libbwrap.a` into its own shared library should keep
  libbwrap's symbols out of that library's interface with
  `-Wl,--exclude-libs,libbwrap.a`, and, when libyaml (or libcap) is linked
  statically too, with `-Wl,--exclude-libs,libyaml.a` (`libcap.a`) as well;
  otherwise the shared library exports libyaml's `yaml_*` functions and
  they interpose on any other libyaml in the process.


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

The [configuration reference](docs/configuration.md) lists all fields,
operations, defaults, and requirements for CLI, YAML, and Python.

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

For instance, `- setenv: [GREETING, 'hello from bwrap']` is equivalent to
`--setenv GREETING 'hello from bwrap'`. See the [mapping fields](docs/configuration.md#mapping-fields)
for the file format.

### Booting from a Docker image

A sandbox can use the layers of a locally pulled Docker image as its root
file system, exactly as they are stored - nothing is extracted, converted or
copied:

```
docker pull ubuntu:24.04
bwrap --from docker://ubuntu:24.04 -- /bin/sh -c 'cat /etc/os-release'
```

The layers are idmapped: what the image owns as root is owned by the user who
runs bwrap (uid and gid) inside the sandbox, so host paths can be bound
anywhere in the image (`--bind ~/src /usr/local/src`) and the image's own tree
can be changed, with every change going to the writable layer. Files the
image gives to other users keep an owner the sandbox cannot map. The layers
stay read-only for good: the broker locks them (MNT_LOCK_READONLY) before
handing them over, so no holder can remount them writable. This needs
Linux 5.19 or later and a file system for the containerd snapshots that
supports idmapped mounts (ext4, btrfs, xfs, among others).

See [source selectors](docs/configuration.md#source-selectors) for the Docker
requirements and writable layer settings. To keep changes for the next run:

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

Launchers can validate a mapping without starting it with
[`bwrap.parse_config(mapping)`](docs/configuration.md#processing-defaults-and-resource-requirements).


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
