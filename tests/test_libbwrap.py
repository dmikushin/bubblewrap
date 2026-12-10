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
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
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


class ConfigSandboxTest(unittest.TestCase):
    def test_catalog_drives_option_arity_and_scope(self):
        root = Path(__file__).resolve().parents[1]
        renderer = runpy.run_path(str(root / "ci/render-config-reference.py"))
        _, options = renderer["catalog_entries"](root / "src/bwrap-config.def")
        help_text = subprocess.check_output([os.environ["BWRAP"], "--help"],
                                            text=True, timeout=10)
        for flag, (arguments, scope, _) in options.items():
            with self.subTest(flag=flag):
                self.assertIn(flag, help_text.split())
                if scope in {"CONTROL", "SOURCE"}:
                    with self.assertRaisesRegex(ValueError, "does not support|Unknown option"):
                        bwrap.parse_config({"options": [{flag[2:]: []}]})
                elif arguments:
                    with self.assertRaisesRegex(ValueError, "takes .*argument"):
                        bwrap.parse_config({"options": [{flag[2:]: []}]})
                else:
                    spec = {"options": [{flag[2:]: []}]}
                    self.assertEqual(bwrap.parse_config(spec), spec)
                    with self.assertRaisesRegex(ValueError, "extra argument"):
                        bwrap.parse_config({"options": [{flag[2:]: ["extra"]}]})

    def test_parse_config_returns_independent_ordered_operations(self):
        first = ["NAME", "first"]
        second = ["NAME", "second"]
        options = [{"setenv": first}, {"setenv": second}]
        command = ["/bin/sh", "with a space", "--"]
        decoded = bwrap.parse_config({"options": options, "command": command})
        first[1] = "changed"
        options.clear()
        command.clear()
        self.assertEqual(decoded, {
            "options": [{"setenv": ["NAME", "first"]}, {"setenv": ["NAME", "second"]}],
            "command": ["/bin/sh", "with a space", "--"],
        })
        self.assertEqual(bwrap.parse_config({}), {"options": []})
        with self.assertRaisesRegex(ValueError, "requires command"):
            bwrap.spawn_config({"options": []})

    def test_parse_config_does_not_consume_a_caller_descriptor(self):
        with tempfile.TemporaryFile(dir="/var/tmp") as payload:
            payload.write(b"unread test data")
            payload.flush()
            payload.seek(2)
            fd = payload.fileno()
            identity = os.fstat(fd)
            config = {"options": [{"file": [str(fd), "/destination"]}]}
            self.assertEqual(bwrap.parse_config(config), config)
            self.assertEqual(os.fstat(fd), identity)
            self.assertEqual(os.lseek(fd, 0, os.SEEK_CUR), 2)

    def test_decoded_config_preserves_operation_and_argument_order(self):
        with tempfile.TemporaryDirectory(dir="/var/tmp") as output:
            options = [{"ro-bind-try": [path, path]}
                       for path in ("/usr", "/bin", "/lib", "/lib64")]
            options += [{"bind": [output, "/out"]},
                        {"setenv": ["VALUE", "first"]},
                        {"setenv": ["VALUE", "second"]}]
            sandbox = bwrap.spawn_config({
                "options": options,
                "command": ["/bin/sh", "-c", 'printf "%s\\n" "$VALUE" "$1" "$2" > /out/result',
                            "sh", "with a space", "--"],
            })
            self.assertEqual(sandbox.wait(timeout=10), 0)
            with open(os.path.join(output, "result")) as result:
                self.assertEqual(result.read(), "second\nwith a space\n--\n")

    def test_cli_yaml_and_python_produce_the_same_result(self):
        executable = os.environ["BWRAP"]
        with tempfile.TemporaryDirectory(dir="/var/tmp") as work:
            config = os.path.join(work, "sandbox.yml")
            bindings = ("/usr", "/bin", "/lib", "/lib64")
            argv = []
            with open(config, "w") as stream:
                stream.write("from: host\noptions:\n")
                for path in bindings:
                    stream.write(f"  - ro-bind-try: [{path}, {path}]\n")
                    argv += ["--ro-bind-try", path, path]
                stream.write('  - setenv: [VALUE, first]\n  - setenv: [VALUE, second]\n'
                             'command: [/bin/sh, -c, \'printf "%s\\n" "$VALUE" "$1" "$$"\', sh, \'with a space\']\n')
            argv += ["--setenv", "VALUE", "first", "--setenv", "VALUE", "second",
                     "--", "/bin/sh", "-c", 'printf "%s\\n" "$VALUE" "$1" "$$"',
                     "sh", "with a space"]
            for args in ([config], argv, ["--from", "host", *argv]):
                result = subprocess.run([executable, *args], capture_output=True,
                                        text=True, check=True, timeout=10)
                self.assertEqual(result.stdout, "second\nwith a space\n2\n")

            options = [{"ro-bind-try": [path, path]} for path in bindings]
            options += [{"setenv": ["VALUE", "first"]},
                        {"setenv": ["VALUE", "second"]}]
            result = subprocess.run(
                [sys.executable, "-c", "import bwrap, sys; "
                 f"spec = {{'from': 'host', 'options': {options!r}, 'command': {argv[-5:]!r}}}; "
                 "sandbox = bwrap.spawn_config(bwrap.parse_config(spec)); "
                 "sys.exit(sandbox.wait())"],
                capture_output=True, text=True, check=True, timeout=10)
            self.assertEqual(result.stdout, "second\nwith a space\n2\n")

    def test_source_selector_does_not_interrupt_mount_modifiers(self):
        options = [{"ro-bind-try": [path, path]}
                   for path in ("/usr", "/bin", "/lib", "/lib64")]
        options += [{"setenv": ["VALUE", "0071"]}, {"perms": ["0700"]},
                    {"dir": ["/sample"]}]
        command = ["/bin/sh", "-c", 'printf "%s\\n" "$VALUE"; stat -c %a /sample']
        spec = {"from": "host", "options": options, "command": command}
        self.assertEqual(bwrap.parse_config(spec), spec)
        cli = [arg for record in options[:-1] for name, args in record.items()
               for arg in [f"--{name}", *args]]
        cli += ["--from", "host", "--dir", "/sample", "--", *command]
        with tempfile.TemporaryDirectory(dir="/var/tmp") as work:
            path = Path(work) / "sandbox.yml"
            path.write_text(json.dumps(spec), encoding="utf-8")
            executable = os.environ["BWRAP"]
            invocations = ([executable, *cli], [executable, str(path)],
                           [sys.executable, "-c", "import bwrap, sys; "
                            f"sandbox = bwrap.spawn_config({spec!r}); "
                            "sys.exit(sandbox.wait())"])
            for argv in invocations:
                with self.subTest(frontend=argv[:2]):
                    result = subprocess.run(argv, text=True, capture_output=True,
                                            timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, "0071\n700\n")

    def test_parse_config_preserves_explicit_source_without_resolving_it(self):
        self.assertEqual(bwrap.parse_config({"from": "host"}),
                         {"from": "host", "options": []})
        source = {"from": "docker://not-resolved:latest", "writable": "/unused"}
        self.assertEqual(bwrap.parse_config(source), {**source, "options": []})

    def test_source_validation_is_shared_across_frontends(self):
        cases = [
            ({"from": "unknown"}, "Invalid --from source"),
            ({"from": "docker://"}, "requires a Docker image reference"),
            ({"from": "host", "writable": "/unused"}, "--writable requires"),
            ({"writable": "/unused"}, "--writable requires"),
        ]
        with tempfile.TemporaryDirectory(dir="/var/tmp") as work:
            config = os.path.join(work, "sandbox.yml")
            for source, diagnostic in cases:
                with self.subTest(source=source):
                    with self.assertRaisesRegex(ValueError, diagnostic):
                        bwrap.parse_config(source)
                    with open(config, "w") as stream:
                        for key, value in source.items():
                            stream.write(f"{key}: '{value}'\n")
                        stream.write("command: [/bin/true]\n")
                    cli = [arg for key, value in source.items()
                           for arg in (f"--{key}", value)]
                    for args in ([config], [*cli, "--", "/bin/true"]):
                        result = subprocess.run([os.environ["BWRAP"], *args],
                                                capture_output=True, text=True, timeout=10)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn(diagnostic, result.stderr)

    def test_dangling_modifiers_are_rejected_by_all_frontends(self):
        cases = [("perms", "0700", "--perms must be followed"),
                 ("size", "4096", "--size must be followed")]
        command = ["/bin/true"]
        with tempfile.TemporaryDirectory(dir="/var/tmp") as work:
            config = os.path.join(work, "sandbox.yml")
            for option, value, diagnostic in cases:
                with self.subTest(option=option):
                    with self.assertRaisesRegex(ValueError, diagnostic):
                        bwrap.spawn_config({"options": [{option: [value]}],
                                            "command": command})
                    with open(config, "w") as stream:
                        stream.write(f"options: [{{{option}: ['{value}']}}]\n"
                                     "command: [/bin/true]\n")
                    for args in ([config], [f"--{option}", value, "--", *command]):
                        result = subprocess.run([os.environ["BWRAP"], *args],
                                                capture_output=True, text=True, timeout=10)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn(diagnostic, result.stderr)

    def test_invalid_yaml_is_rejected_before_start(self):
        command = 'command: [/bin/sh, -c, "echo command-started"]\n'
        bindings = ''.join(f'  - ro-bind-try: [{path}, {path}]\n'
                           for path in ("/usr", "/bin", "/lib", "/lib64"))
        base = 'options:\n' + bindings
        documents = [
            (base + command * 2, "duplicate 'command' key"),
            (base + command + '---\n' + command, 'exactly one YAML document'),
            (base + command.replace('command: [', 'command: &cmd ['),
             'aliases, anchors and explicit tags'),
            (base + '  - dev: [/dev, extra]\n' + command, '--dev has 1 extra argument'),
            (base + '  - setenv: [KEY]\n  - proc: [/proc]\n' + command,
             '--setenv takes two arguments'),
            (base + '  - args: ["0"]\n' + command, 'Configuration does not support --args'),
        ]
        with tempfile.TemporaryDirectory(dir="/var/tmp") as work:
            config = os.path.join(work, "sandbox.yml")
            for document, diagnostic in documents:
                with self.subTest(document=document):
                    with open(config, "w") as stream:
                        stream.write(document)
                    result = subprocess.run([os.environ["BWRAP"], config],
                                            capture_output=True, text=True, timeout=10)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(config, result.stderr)
                    self.assertIn(diagnostic, result.stderr)
                    self.assertEqual(result.stdout, "")

    def test_invalid_config_reports_the_specific_error(self):
        command = ["/bin/true"]
        configs = [
            ([], TypeError, "configuration must be a mapping"),
            ({"command": command, "options": [["dev", "/dev"]]}, TypeError,
             "each configuration option must be a mapping"),
            ({"command": []}, ValueError, "requires a non-empty command"),
            ({"command": command, "unknown": []}, ValueError, "unknown or duplicate configuration key"),
            ({"command": command, "options": [{"dev": ["/dev", "extra"]}]}, ValueError,
             "--dev has 1 extra argument"),
            ({"command": command, "options": [{"setenv": ["KEY"]}, {"proc": ["/proc"]}]},
             ValueError, "--setenv takes two arguments"),
            ({"command": command, "options": [{"perms": ["0700"]}]}, ValueError,
             "--perms must be followed"),
            ({"command": command, "options": [{"args": ["0"]}]}, ValueError,
             "Configuration does not support --args"),
        ]
        for config, exception, diagnostic in configs:
            with self.subTest(config=config), self.assertRaisesRegex(exception, diagnostic):
                bwrap.spawn_config(config)


if __name__ == "__main__":
    unittest.main(verbosity=2)
