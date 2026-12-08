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
import gc
import os
import shutil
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
            # The directory may already be gone by the time atexit runs.
            try:
                with open(cls.atexit_marker, "w"):
                    pass
            except OSError:
                pass

        atexit.register(mark)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmpdir, ignore_errors=True)

    def shared_options(self):
        """The same shape as the default sandbox: the directories a program
        needs, on an otherwise empty root, with a pid namespace and
        die_with_parent, which is what terminate() relies on."""
        options = bwrap.Options()
        for path in ("/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc"):
            options.ro_bind(path, path, True)
        options.tmpfs("/tmp")
        options.proc("/proc")
        options.dev("/dev")
        options.dir("/var/tmp")
        options.bind(self.tmpdir, "/var/tmp")
        options.unshare(bwrap.UNSHARE_PID)
        options.die_with_parent()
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

    def processes_with_tag(self, tag):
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

    def test_terminate_stops_the_sandbox_and_the_processes_inside_it(self):
        """Including a daemon: a process that left the process tree of the
        sandbox must not outlive terminate() either."""
        tag = "bwrap-pytest-terminate-%d" % os.getpid()
        # The sandbox sees self.tmpdir at /var/tmp, so the marker it creates
        # is /var/tmp/started-<tag> inside and self.tmpdir/started-<tag> on
        # the host.
        started = os.path.join(self.tmpdir, "started-%s" % tag)
        options = self.shared_options()
        # The daemon is a shell loop rather than a single command: /bin/sh
        # replaces itself with "sleep" for a one-command script, and the tag
        # would disappear from its command line.
        sandbox = bwrap.spawn(
            ["/bin/sh", "-c",
             'setsid nohup /bin/sh -c "while :; do sleep 5; done" %s '
             '>/dev/null 2>&1 & '
             'touch /var/tmp/started-%s; sleep 300' % (tag, tag)],
            options)

        deadline = time.monotonic() + 10
        while not os.path.exists(started) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertTrue(os.path.exists(started), "the sandbox must have started")

        deadline = time.monotonic() + 10
        while not self.processes_with_tag(tag) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertTrue(self.processes_with_tag(tag),
                        "the daemon must be running before terminate()")

        sandbox.terminate()
        self.assertEqual(sandbox.wait(timeout=10), 128 + 15)

        deadline = time.monotonic() + 10
        while self.processes_with_tag(tag) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(self.processes_with_tag(tag), [],
                         "no process of the sandbox may outlive terminate()")


    def test_kill_leaves_nothing_behind_with_caller_options(self):
        """Options built by the caller do not get a pid namespace of their
        own; the module adds one, so kill() still takes everything down."""
        tag = "bwrap-pytest-caller-options-%d" % os.getpid()
        options = bwrap.Options()
        for path in ("/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc"):
            options.ro_bind(path, path, True)
        options.proc("/proc")
        options.dev("/dev")
        options.tmpfs("/tmp")

        sandbox = bwrap.spawn(
            ["/bin/sh", "-c",
             'setsid /bin/sh -c "while :; do sleep 5; done" %s >/dev/null 2>&1 & '
             'sleep 300' % tag],
            options)

        deadline = time.monotonic() + 10
        while not self.processes_with_tag(tag) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertTrue(self.processes_with_tag(tag),
                        "the daemon must be running before kill()")

        sandbox.kill()
        self.assertIsNotNone(sandbox.wait(timeout=10))

        deadline = time.monotonic() + 10
        while self.processes_with_tag(tag) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(self.processes_with_tag(tag), [],
                         "kill() must leave no process behind")

    def test_a_forked_child_does_not_keep_the_sandbox_alive(self):
        """The sandbox belongs to the process that started it. A child of
        that process must not keep it alive."""
        tag = "bwrap-pytest-fork-%d" % os.getpid()

        owner = os.fork()
        if owner == 0:
            bwrap.run_script("sleep 300 # %s" % tag)
            grandchild = os.fork()
            if grandchild == 0:
                time.sleep(4)
                os._exit(0)
            os._exit(0)

        os.waitpid(owner, 0)

        deadline = time.monotonic() + 10
        while self.processes_with_tag(tag) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(self.processes_with_tag(tag), [],
                         "the sandbox must not outlive the process that started it")


    def test_kill_right_after_spawn_leaves_nothing_behind(self):
        """A sandbox that has not armed anything yet must still go away: the
        existing kill tests wait for a process to appear, which is exactly
        the window this one covers."""
        tag = "bwrap-pytest-immediate-%d" % os.getpid()

        for delay in (0, 0.005, 0.02):
            for _ in range(10):
                sandbox = bwrap.spawn(
                    ["/bin/sh", "-c",
                     'setsid /bin/sh -c "while :; do sleep 5; done" %s '
                     '>/dev/null 2>&1 & sleep 300' % tag])
                if delay:
                    time.sleep(delay)
                sandbox.kill()
                sandbox.wait(timeout=10)

        deadline = time.monotonic() + 10
        while self.processes_with_tag(tag) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(self.processes_with_tag(tag), [],
                         "kill() right after spawn() must leave no process behind")

    def test_a_forked_child_cannot_touch_the_sandbox_of_its_parent(self):
        sandbox = bwrap.run_script("sleep 300")

        pid = os.fork()
        if pid == 0:
            del sandbox          # the child's copy must not take it down
            os._exit(0)
        os.waitpid(pid, 0)

        time.sleep(0.3)
        self.assertIsNone(sandbox.poll(),
                          "the sandbox of the parent must outlive a forked child")

        pid = os.fork()
        if pid == 0:
            try:
                sandbox.terminate()
                os._exit(1)      # it must not have worked
            except RuntimeError:
                os._exit(0)
        _, status = os.waitpid(pid, 0)
        self.assertEqual(os.WEXITSTATUS(status), 0,
                         "a forked child must not be able to terminate the sandbox")
        self.assertIsNone(sandbox.poll())

        sandbox.terminate()
        sandbox.wait(timeout=10)

    def test_a_sandbox_survives_the_thread_that_spawned_it(self):
        """A sandbox is a process of its own: the thread that called spawn()
        may come and go without taking the sandbox with it."""
        tag = "bwrap-pytest-thread-%d" % os.getpid()
        box = {}

        def spawner():
            box["sandbox"] = bwrap.spawn(
                ["/bin/sh", "-c", "while :; do sleep 5; done", tag])

        thread = threading.Thread(target=spawner)
        thread.start()
        thread.join()

        deadline = time.monotonic() + 10
        while not self.processes_with_tag(tag) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertIsNone(box["sandbox"].poll(),
                          "the sandbox must outlive the thread that spawned it")
        self.assertTrue(self.processes_with_tag(tag),
                        "the command of the sandbox must still be running")

        box["sandbox"].terminate()
        box["sandbox"].wait(timeout=10)

    def test_dropping_the_sandbox_takes_it_down(self):
        """A sandbox nobody holds a handle for can never be reached again,
        so it goes away with its Sandbox - and no zombie is left behind."""
        tag = "bwrap-pytest-drop-%d" % os.getpid()
        sandbox = bwrap.spawn(
            ["/bin/sh", "-c", "while :; do sleep 5; done", tag])
        pid = sandbox.pid

        deadline = time.monotonic() + 10
        while not self.processes_with_tag(tag) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertTrue(self.processes_with_tag(tag),
                        "the sandbox must be running")

        del sandbox
        gc.collect()

        deadline = time.monotonic() + 10
        while self.processes_with_tag(tag) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(self.processes_with_tag(tag), [],
                         "the sandbox must be gone once its object is")
        self.assertFalse(os.path.exists("/proc/%d" % pid),
                         "the supervisor must be reaped, not left as a zombie")

    def test_two_threads_waiting_see_the_same_exit_status(self):
        """Only one waiter collects the status; the other gets ECHILD and
        must not replace what the first one found."""
        sandbox = bwrap.run_script("sleep 0.5; exit 7")
        results = []
        barrier = threading.Barrier(2)

        def waiter():
            barrier.wait()
            results.append(sandbox.wait())

        threads = [threading.Thread(target=waiter) for _ in range(2)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()

        self.assertEqual(sorted(results), [7, 7],
                         "both waiters must see the real exit status")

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
