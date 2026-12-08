#!/usr/bin/env python3
# Tests for the Python bindings of libbwrap
# Copyright (C) 2016 Alexander Larsson
# SPDX-License-Identifier: LGPL-2.0-or-later

"""The Python frontend starts sandboxes in the background and never waits on
its own; these tests check that, and that nothing the library does leaks into
the interpreter: no terminating the process on a bad option, no changes to
os.environ, no file descriptors of the caller inside the sandbox, no atexit
handlers running in the supervisor process."""

import atexit
import os
import tempfile
import threading
import time
import unittest

import bwrap


class BackgroundSandboxTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmpdir = tempfile.mkdtemp(prefix="bwrap-pytest.", dir="/var/tmp")
        cls.atexit_marker = os.path.join(cls.tmpdir, "atexit-ran")
        cls.parent_only = os.path.join(cls.tmpdir, "parent-only")

        def mark():
            with open(cls.atexit_marker, "w"):
                pass

        atexit.register(mark)

    def shared_options(self):
        options = bwrap.Options()
        options.ro_bind("/", "/")
        options.tmpfs("/tmp")
        options.proc("/proc")
        options.dev("/dev")
        options.bind(self.tmpdir, "/var/tmp")
        return options

    def test_spawn_returns_while_the_sandbox_runs(self):
        started = time.monotonic()
        sandbox = bwrap.spawn(["/bin/sh", "-c", "sleep 1; exit 3"])
        elapsed = time.monotonic() - started

        self.assertLess(elapsed, 0.5, "spawn() must not wait for the sandbox")
        self.assertIsNone(sandbox.poll(), "the sandbox must still be running")
        self.assertEqual(sandbox.wait(), 3)

    def test_wait_with_a_timeout_returns_none_on_expiry(self):
        sandbox = bwrap.run_script("sleep 2; exit 5")

        self.assertIsNone(sandbox.wait(timeout=0.2))
        self.assertIsNone(sandbox.poll())
        self.assertEqual(sandbox.wait(), 5)
        self.assertEqual(sandbox.poll(), 5, "a reaped sandbox keeps its status")

    def test_run_script_executes_the_script_text(self):
        sandbox = bwrap.run_script("echo hello > /var/tmp/script-output",
                                   self.shared_options())

        self.assertEqual(sandbox.wait(), 0)

        with open(os.path.join(self.tmpdir, "script-output")) as output:
            self.assertEqual(output.read().strip(), "hello")

    def test_an_invalid_option_raises_instead_of_killing_the_interpreter(self):
        options = bwrap.Options()

        with self.assertRaises(ValueError) as raised:
            options.parse_argv(["--no-such-option"])

        self.assertIn("--no-such-option", str(raised.exception))

        with self.assertRaises(ValueError):
            options.parse_argv(["--size", "1024", "--ro-bind", "/", "/", "true"])

    def test_parsing_does_not_touch_the_environment_of_the_caller(self):
        os.environ["BWRAP_PYTEST_MARKER"] = "keep"
        options = bwrap.Options()

        options.parse_argv(["--clearenv", "--setenv", "A", "B", "true"])

        self.assertEqual(os.environ.get("BWRAP_PYTEST_MARKER"), "keep")
        self.assertNotIn("A", os.environ)
        self.assertTrue(options.has_command())

    def test_a_file_descriptor_of_the_caller_does_not_leak(self):
        parent_fd = os.open(self.parent_only, os.O_CREAT | os.O_RDWR, 0o600)
        try:
            options = self.shared_options()
            sandbox = bwrap.spawn(
                ["/bin/sh", "-c",
                 "readlink /proc/self/fd/* > /var/tmp/fds.txt 2>/dev/null; exit 0"],
                options)
            self.assertEqual(sandbox.wait(), 0)
        finally:
            os.close(parent_fd)

        with open(os.path.join(self.tmpdir, "fds.txt")) as listing:
            targets = [line.strip() for line in listing if line.strip()]

        self.assertTrue(targets, "the sandbox must have listed its own descriptors")
        self.assertNotIn(os.path.realpath(self.parent_only), targets)

    def test_terminate_stops_the_sandbox_and_the_processes_inside_it(self):
        options = self.shared_options()
        sandbox = bwrap.spawn(
            ["/bin/sh", "-c",
             "echo $$ > /var/tmp/inner-pid; sleep 300 & wait"],
            options)

        pid_file = os.path.join(self.tmpdir, "inner-pid")
        deadline = time.monotonic() + 10
        while not os.path.exists(pid_file) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertTrue(os.path.exists(pid_file), "the sandbox must have started")

        with open(pid_file) as pid_stream:
            inner_pid = int(pid_stream.read().strip())

        sandbox.terminate()
        self.assertEqual(sandbox.wait(timeout=10), 128 + 15)

        deadline = time.monotonic() + 10
        while os.path.exists("/proc/%d" % inner_pid) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertFalse(os.path.exists("/proc/%d" % inner_pid),
                         "no process of the sandbox may outlive terminate()")

    def test_the_supervisor_does_not_run_the_atexit_handlers(self):
        sandbox = bwrap.run_script("exit 0")
        self.assertEqual(sandbox.wait(), 0)
        self.assertFalse(os.path.exists(self.atexit_marker))

    def test_fifty_sandboxes_from_a_threaded_process(self):
        stop = threading.Event()
        errors = []

        def churn():
            while not stop.is_set():
                time.sleep(0.001)

        threads = [threading.Thread(target=churn) for _ in range(4)]
        for thread in threads:
            thread.start()

        try:
            for i in range(50):
                sandbox = bwrap.spawn(["/bin/true"])
                status = sandbox.wait(timeout=30)
                if status != 0:
                    errors.append("sandbox %d exited with %r" % (i, status))
        finally:
            stop.set()
            for thread in threads:
                thread.join()

        self.assertEqual(errors, [])
        self.assertFalse(os.path.exists(self.atexit_marker))


if __name__ == "__main__":
    unittest.main(verbosity=2)
