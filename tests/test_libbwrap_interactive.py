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
import shutil
import socket
import subprocess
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


def private_key_directories():
    """Where the module may put a temporary host key, in the order it tries
    them."""
    directories = []
    runtime_dir = os.environ.get("XDG_RUNTIME_DIR")
    if runtime_dir:
        directories.append(runtime_dir)
    directories.append("/run/user/%d" % os.getuid())
    return [d for d in directories if os.path.isdir(d)]


class InteractiveSandboxTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not hasattr(bwrap, "interactive"):
            raise unittest.SkipTest("the module was built without SSH support")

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

    def setUp(self):
        self.sandboxes = []

    def tearDown(self):
        for sandbox in self.sandboxes:
            sandbox.terminate()
            sandbox.wait(timeout=10)

    def start(self, workspace):
        sandbox = bwrap.interactive(self.public_key, workspace)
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

        sandbox.terminate()
        self.assertIsNotNone(sandbox.wait(timeout=10))

        # The supervisor is gone once wait() returns; the processes inside
        # the sandbox may still be on their way out, so give the port a
        # bounded moment to come back.
        deadline = time.monotonic() + 5.0
        while not port_is_free(port) and time.monotonic() < deadline:
            time.sleep(0.05)

        self.assertTrue(port_is_free(port),
                        "terminate() must leave the port free")

    def test_every_sandbox_gets_its_own_host_key(self):
        first = self.start(os.path.join(self.tmpdir, "work-key1"))
        second = self.start(os.path.join(self.tmpdir, "work-key2"))

        self.assertTrue(first.wait_ready(timeout=30.0))
        self.assertTrue(second.wait_ready(timeout=30.0))

        self.assertNotEqual(first.host_public_key, second.host_public_key,
                            "the host key must not be reused between sandboxes")

    def test_workspace_is_required(self):
        with self.assertRaises(TypeError):
            bwrap.interactive(self.public_key)


if __name__ == "__main__":
    unittest.main(verbosity=2)
