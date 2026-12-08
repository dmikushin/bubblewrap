#!/usr/bin/env python3
# Tests for interactive sandboxes of the Python bindings of libbwrap
# Copyright (C) 2016 Alexander Larsson
# SPDX-License-Identifier: LGPL-2.0-or-later

"""An interactive sandbox is a background sandbox whose init process is an SSH
server: bwrap.interactive() returns immediately, the port is reachable on the
host loopback, the server is pid 1 inside the sandbox (there is no separate
daemon to keep track of), and terminate() tears the whole thing down."""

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
            # need a real session; the ssh test skips itself without ssh-keygen.
            cls.public_key = ("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAI"
                              + "A" * 43 + " bwrap-test")

    def setUp(self):
        self.sandboxes = []

    def tearDown(self):
        for sandbox in self.sandboxes:
            sandbox.terminate()
            sandbox.wait(timeout=10)

    def start(self, **kwargs):
        sandbox = bwrap.interactive(self.public_key, **kwargs)
        self.sandboxes.append(sandbox)
        return sandbox

    def ssh(self, sandbox, command):
        return subprocess.run(
            [SSH, "-i", self.client_key,
             "-o", "StrictHostKeyChecking=no",
             "-o", "UserKnownHostsFile=/dev/null",
             "-o", "ForwardAgent=no",
             "-p", str(sandbox.port),
             "%s@127.0.0.1" % self.user, command],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            universal_newlines=True, timeout=60)

    def test_the_sandbox_becomes_ready(self):
        sandbox = self.start(workspace=os.path.join(self.tmpdir, "work-ready"))

        self.assertGreater(sandbox.port, 0)
        self.assertTrue(sandbox.wait_ready(timeout=30.0),
                        "the SSH server of the sandbox must accept connections")
        self.assertIsNone(sandbox.poll(), "the sandbox must still be running")

    def test_the_ssh_server_is_the_init_process(self):
        if SSH is None or SSH_KEYGEN is None:
            self.skipTest("ssh and ssh-keygen are needed for a real session")

        workspace = os.path.join(self.tmpdir, "work-init")
        sandbox = self.start(workspace=workspace)
        self.assertTrue(sandbox.wait_ready(timeout=30.0))

        result = self.ssh(sandbox, 'tr "\\0" " " < /proc/1/cmdline; echo; touch ~/work/from-ssh')

        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("/run/bwrap-ssh/init", result.stdout,
                      "pid 1 of the sandbox must be the SSH server itself")
        self.assertTrue(os.path.exists(os.path.join(workspace, "from-ssh")),
                        "the workspace must be writable from the session")

    def test_terminate_stops_everything_and_frees_the_port(self):
        sandbox = self.start(workspace=os.path.join(self.tmpdir, "work-stop"))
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
        first = self.start(workspace=os.path.join(self.tmpdir, "work-key1"))
        second = self.start(workspace=os.path.join(self.tmpdir, "work-key2"))

        self.assertTrue(first.wait_ready(timeout=30.0))
        self.assertTrue(second.wait_ready(timeout=30.0))

        self.assertNotEqual(first.host_key_path, second.host_key_path)

        with open(first.host_key_path, "rb") as one, \
             open(second.host_key_path, "rb") as two:
            self.assertNotEqual(one.read(), two.read(),
                                "the host key must not be reused between sandboxes")


if __name__ == "__main__":
    unittest.main(verbosity=2)
