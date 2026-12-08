#!/usr/bin/env python3
# Tests for interactive sandboxes of the Python bindings of libbwrap
# Copyright (C) 2016 Alexander Larsson
# SPDX-License-Identifier: LGPL-2.0-or-later

"""An interactive sandbox is a background sandbox whose init process is an SSH
server: bwrap.interactive() returns immediately, the port is reachable on the
host loopback, the server is pid 1 inside the sandbox (there is no separate
daemon to keep track of), and terminate() tears the whole thing down.

Nothing may be left on the host: the workspace is the caller's, and the host
key exists only inside the sandbox."""

import os
import pwd
import shlex
import shutil
import socket
import subprocess
import threading
import tempfile
import time
import unittest

import bwrap

SSH = shutil.which("ssh")
SSH_KEYGEN = shutil.which("ssh-keygen")


def port_is_free(port):
    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(("127.0.0.1", port))
        return True
    except OSError:
        return False
    finally:
        probe.close()


def processes_with_tag(tag):
    """Every process whose command line contains tag."""
    found = []
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open("/proc/%s/cmdline" % entry, "rb") as cmdline:
                if tag.encode() in cmdline.read():
                    found.append(int(entry))
        except OSError:
            continue
    return found


class FakeListener:
    """Something else that holds a port: it accepts connections and either
    says nothing or pretends to be an SSH server."""

    def __init__(self, banner=None, port=0):
        self.banner = banner
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.socket.bind(("127.0.0.1", port))
        self.socket.listen(4)
        self.port = self.socket.getsockname()[1]
        self.stop = False
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self):
        while not self.stop:
            try:
                connection, _ = self.socket.accept()
            except OSError:
                return
            with connection:
                if self.banner is not None:
                    try:
                        connection.sendall(self.banner)
                        time.sleep(0.5)
                    except OSError:
                        pass

    def close(self):
        self.stop = True
        self.socket.close()


def private_key_directories():
    """Where the module may put a temporary host key. With XDG_RUNTIME_DIR
    set to a tmpfs - which is what this test does - that is the only
    directory it uses, so watching the shared /run/user directory as well
    would only pick up directories of other tests."""
    runtime_dir = os.environ.get("XDG_RUNTIME_DIR")
    if runtime_dir and os.path.isdir(runtime_dir):
        return [runtime_dir]

    return [d for d in ("/run/user/%d" % os.getuid(), "/dev/shm")
            if os.path.isdir(d)]


class InteractiveSandboxTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not hasattr(bwrap, "interactive"):
            raise unittest.SkipTest("the module was built without SSH support")

        # Another test of the suite creates directories of its own in the
        # shared XDG_RUNTIME_DIR while it runs, and this test watches that
        # directory; it gets one of its own.
        cls.saved_runtime_dir = os.environ.get("XDG_RUNTIME_DIR")
        # /dev/shm is a tmpfs: the module refuses a runtime directory on a
        # persistent file system, because the private key must not reach a
        # disk.
        cls.runtime_dir = tempfile.mkdtemp(prefix="bwrap-pytest-runtime.",
                                           dir="/dev/shm")
        os.environ["XDG_RUNTIME_DIR"] = cls.runtime_dir

        cls.tmpdir = tempfile.mkdtemp(prefix="bwrap-pytest-ssh.", dir="/var/tmp")
        cls.client_key = os.path.join(cls.tmpdir, "client")
        cls.user = pwd.getpwuid(os.getuid()).pw_name

        if SSH_KEYGEN is not None:
            subprocess.run(
                [SSH_KEYGEN, "-q", "-t", "ed25519", "-N", "", "-f", cls.client_key],
                check=True)
            with open(cls.client_key + ".pub") as public:
                cls.public_key = public.read().strip()
        else:
            # A syntactically valid key is enough for everything that does not
            # need a real session; the ssh tests skip themselves without
            # ssh-keygen.
            cls.public_key = ("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAI"
                              + "A" * 43 + " bwrap-test")

    @classmethod
    def tearDownClass(cls):
        # The directory holds an unencrypted client key; it must not stay.
        shutil.rmtree(cls.tmpdir, ignore_errors=True)
        shutil.rmtree(cls.runtime_dir, ignore_errors=True)
        if cls.saved_runtime_dir is None:
            del os.environ["XDG_RUNTIME_DIR"]
        else:
            os.environ["XDG_RUNTIME_DIR"] = cls.saved_runtime_dir

    def setUp(self):
        self.sandboxes = []

    def tearDown(self):
        for sandbox in self.sandboxes:
            sandbox.terminate()
            sandbox.wait(timeout=10)

    def start(self, workspace, port=None):
        sandbox = bwrap.interactive(self.public_key, workspace, port=port)
        self.sandboxes.append(sandbox)
        return sandbox

    def ssh(self, sandbox, command):
        """A session that pins the host key the sandbox reported."""
        known_hosts = os.path.join(self.tmpdir, "known_hosts-%d" % sandbox.port)
        with open(known_hosts, "w") as hosts:
            hosts.write("[127.0.0.1]:%d %s\n" % (sandbox.port,
                                                  sandbox.host_public_key))
        return subprocess.run(
            [SSH, "-i", self.client_key,
             "-o", "StrictHostKeyChecking=yes",
             "-o", "UserKnownHostsFile=" + known_hosts,
             "-o", "ForwardAgent=no",
             "-p", str(sandbox.port),
             "%s@127.0.0.1" % self.user, command],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            universal_newlines=True, timeout=60)

    def test_the_sandbox_becomes_ready(self):
        sandbox = self.start(os.path.join(self.tmpdir, "work-ready"))

        self.assertGreater(sandbox.port, 0)
        self.assertTrue(sandbox.wait_ready(timeout=30.0),
                        "the SSH server of the sandbox must accept connections")
        self.assertIsNone(sandbox.poll(), "the sandbox must still be running")

    def test_the_host_public_key_is_reported(self):
        sandbox = self.start(os.path.join(self.tmpdir, "work-pubkey"))

        self.assertTrue(sandbox.host_public_key.startswith("ssh-ed25519 "),
                        "the module must report the public key of the host key")
        self.assertNotIn("\n", sandbox.host_public_key,
                         "only the key line may be reported")

    def test_the_ssh_server_is_the_init_process(self):
        if SSH is None or SSH_KEYGEN is None:
            self.skipTest("ssh and ssh-keygen are needed for a real session")

        workspace = os.path.join(self.tmpdir, "work-init")
        sandbox = self.start(workspace)
        self.assertTrue(sandbox.wait_ready(timeout=30.0))

        result = self.ssh(sandbox,
                          'tr "\\0" " " < /proc/1/cmdline; echo; touch ~/work/from-ssh')

        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("/run/bwrap-ssh/init", result.stdout,
                      "pid 1 of the sandbox must be the SSH server itself")
        self.assertTrue(os.path.exists(os.path.join(workspace, "from-ssh")),
                        "the workspace must be writable from the session")

    def test_nothing_is_left_on_the_host(self):
        workspace = os.path.join(self.tmpdir, "work-leftovers")
        watched = private_key_directories() + [self.tmpdir]
        before = {d: set(os.listdir(d)) for d in watched}

        sandbox = self.start(workspace)
        self.assertTrue(sandbox.wait_ready(timeout=30.0))

        for directory in watched:
            new_entries = set(os.listdir(directory)) - before[directory]
            if directory == self.tmpdir:
                new_entries.discard(os.path.basename(workspace))
            self.assertEqual(new_entries, set(),
                             "%s must not gain entries: %r"
                             % (directory, sorted(new_entries)))

    def test_terminate_stops_everything_and_frees_the_port(self):
        sandbox = self.start(os.path.join(self.tmpdir, "work-stop"))
        self.assertTrue(sandbox.wait_ready(timeout=30.0))
        port = sandbox.port

        tag = "bwrap-pytest-interactive-stop-%d-%d" % (os.getpid(), port)
        if SSH is not None and SSH_KEYGEN is not None:
            # A daemon inside the sandbox: a process that leaves the process
            # tree must not outlive terminate() either.
            result = self.ssh(
                sandbox,
                'setsid nohup /bin/sh -c "while :; do sleep 5; done" %s '
                '>/dev/null 2>&1 &' % tag)
            self.assertEqual(result.returncode, 0, result.stdout)
            deadline = time.monotonic() + 10.0
            while not processes_with_tag(tag) and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(processes_with_tag(tag),
                            "the daemon must be running before terminate()")

        sandbox.terminate()
        self.assertIsNotNone(sandbox.wait(timeout=10))

        # The supervisor is gone once wait() returns; the processes inside
        # the sandbox may still be on their way out, so give them a bounded
        # moment.
        deadline = time.monotonic() + 5.0
        while (not port_is_free(port) or processes_with_tag(tag)) \
                and time.monotonic() < deadline:
            time.sleep(0.05)

        self.assertTrue(port_is_free(port),
                        "terminate() must leave the port free")
        self.assertEqual(processes_with_tag(tag), [],
                         "no process of the sandbox may outlive terminate()")

    def test_interactive_fails_when_a_silent_listener_holds_the_port(self):
        """The SSH server cannot bind a port that is taken, and interactive()
        must say so instead of handing back a sandbox that is already dead."""
        listener = FakeListener()
        try:
            with self.assertRaises(OSError) as raised:
                bwrap.interactive(self.public_key,
                                  os.path.join(self.tmpdir, "work-silent"),
                                  port=listener.port)
            self.assertIn(str(listener.port), str(raised.exception))
        finally:
            listener.close()

    def test_interactive_fails_when_a_fake_ssh_server_holds_the_port(self):
        """A banner is not enough either: it is not our sandbox that sent
        it, and ours could not have started at all."""
        listener = FakeListener(banner=b"SSH-2.0-fake\r\n")
        try:
            with self.assertRaises(OSError):
                bwrap.interactive(self.public_key,
                                  os.path.join(self.tmpdir, "work-fake"),
                                  port=listener.port)
        finally:
            listener.close()

    def test_wait_ready_ignores_a_banner_once_the_sandbox_is_gone(self):
        """A banner on the port means nothing when the sandbox is dead."""
        if SSH is None or SSH_KEYGEN is None:
            self.skipTest("ssh and ssh-keygen are needed for a real session")

        sandbox = self.start(os.path.join(self.tmpdir, "work-banner"))
        self.assertTrue(sandbox.wait_ready(timeout=30.0))
        port = sandbox.port

        sandbox.kill()
        sandbox.wait(timeout=10)

        # The port of the sandbox is only free once its processes are gone.
        deadline = time.monotonic() + 10.0
        while not port_is_free(port) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertTrue(port_is_free(port), "the sandbox must free its port")

        listener = FakeListener(banner=b"SSH-2.0-fake\r\n", port=port)
        try:
            self.assertFalse(sandbox.wait_ready(timeout=3.0),
                             "a foreign banner must not count as the sandbox")
        finally:
            listener.close()

    def test_every_sandbox_gets_its_own_host_key(self):
        first = self.start(os.path.join(self.tmpdir, "work-key1"))
        second = self.start(os.path.join(self.tmpdir, "work-key2"))

        self.assertTrue(first.wait_ready(timeout=30.0))
        self.assertTrue(second.wait_ready(timeout=30.0))

        self.assertNotEqual(first.host_public_key, second.host_public_key,
                            "the host key must not be reused between sandboxes")

    def test_a_client_key_is_generated_when_none_is_given(self):
        """interactive() without a public key authorizes a throw-away key of
        its own and hands back a command line that uses it."""
        if SSH_KEYGEN is None:
            self.skipTest("ssh-keygen is needed to generate a client key")

        workspace = os.path.join(self.tmpdir, "work-autokey")
        sandbox = bwrap.interactive(None, workspace)
        self.sandboxes.append(sandbox)
        self.assertTrue(sandbox.wait_ready(timeout=30.0))

        self.assertTrue(os.path.exists(sandbox.client_key),
                        "the generated private key must exist")
        self.assertTrue(sandbox.client_key.startswith(workspace),
                        "the key belongs to the workspace of the caller")
        self.assertIn("StrictHostKeyChecking=yes", sandbox.connect_command)

        if SSH is None:
            self.skipTest("no ssh client to connect with")

        result = subprocess.run(
            shlex.split(sandbox.connect_command) + ["echo AUTO_KEY_OK"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            universal_newlines=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("AUTO_KEY_OK", result.stdout)

    def test_workspace_is_required(self):
        with self.assertRaises(TypeError):
            bwrap.interactive(self.public_key)


if __name__ == "__main__":
    unittest.main(verbosity=2)
