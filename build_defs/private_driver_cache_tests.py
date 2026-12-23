"""Tests for build_defs/private_driver_cache.sh, which gives a test a driver cache in memory."""

import contextlib
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile
import time
import unittest

SCRIPT = str(Path(os.environ["TEST_SRCDIR"]) / os.environ["TEST_WORKSPACE"]
             / "build_defs/private_driver_cache.sh")
CACHE_VARIABLES = ("MESA_SHADER_CACHE_DIR", "MESA_SHADER_CACHE_DISABLE",
                   "MESA_SHADER_CACHE_MAX_SIZE")
# Turns a hang into a named failure. No passing case waits for it.
HANG_GUARD_SECONDS = 30
# Reports the cache directory, then waits until the case has found the helper.
START = ("import os, signal, sys; cache = os.environ['MESA_SHADER_CACHE_DIR'];"
         " print(cache, flush=True); sys.stdin.readline()\n")


def _ended(helper, seconds):
    """Whether a process, given by its pidfd, ends within the time."""
    return bool(select.select([helper], [], [], seconds)[0])


def _descriptors(pid):
    """The open files of a process, by descriptor."""
    return {int(entry.name): os.readlink(entry.path) for entry in os.scandir(f"/proc/{pid}/fd")}


def _readers_of(fifo):
    """The processes that have the FIFO as standard input."""
    found = []
    for process in Path("/proc").glob("[0-9]*"):
        with contextlib.suppress(OSError):
            if os.readlink(process / "fd/0") == str(fifo):
                found.append(int(process.name))
    return found


@unittest.skipUnless(sys.platform == "linux", "the driver cache wrapper is for Linux")
class PrivateDriverCacheTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(dir=os.environ.get("TEST_TMPDIR"))
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve() / "caches"
        self.root.mkdir()

    def start(self, code, *args, pass_fds=(), **extra):
        env = {k: v for k, v in os.environ.items() if k not in CACHE_VARIABLES}
        env |= {"DONNER_DRIVER_CACHE_ROOT": str(self.root)} | extra
        return subprocess.Popen([SCRIPT, sys.executable, "-c", code, *args], env=env, text=True,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, start_new_session=True,
                                pass_fds=pass_fds)

    @contextlib.contextmanager
    def wrapped(self, code, *args, **extra):
        """Runs code under the wrapper. Yields its process, cache directory and helper's pidfd.

        On leaving, waits for the helper itself to end, so a directory that is still there
        afterwards was never going to be removed.
        """
        with self.start(START + code, *args, **extra) as child:
            helper = -1
            try:
                ready, _, _ = select.select([child.stdout], [], [], HANG_GUARD_SECONDS)
                self.assertEqual([child.stdout], ready, "the test did not start")
                cache = Path(child.stdout.readline().strip())
                readers = _readers_of(cache / "alive")
                self.assertEqual(1, len(readers), "expected one helper process")
                helper = os.pidfd_open(readers[0])
                yield child, cache, helper
                self.assertTrue(_ended(helper, HANG_GUARD_SECONDS), "the helper is still running")
            finally:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(child.pid, signal.SIGKILL)
                if helper >= 0:
                    os.close(helper)

    def finish(self, child, stdin=""):
        """Lets the code run to its end. Returns its exit status, output and errors."""
        output, errors = child.communicate("\n" + stdin, timeout=HANG_GUARD_SECONDS)
        return child.returncode, output, errors

    def assert_nothing_left(self):
        self.assertEqual([], sorted(path.name for path in self.root.iterdir()))

    def test_gives_each_run_its_own_bounded_directory_and_removes_it(self):
        code = ("os.makedirs(cache + '/sub/dir'); open(cache + '/sub/entry', 'w').close();"
                "print(oct(os.stat(cache).st_mode & 0o777),"
                " os.environ['MESA_SHADER_CACHE_MAX_SIZE'])")
        caches = set()
        for _ in range(2):
            with self.wrapped(code) as (child, cache, _):
                self.assertEqual((0, "0o700 16M\n", ""), self.finish(child))
            self.assertEqual(self.root, cache.parent)
            caches.add(cache)
            self.assert_nothing_left()
        self.assertEqual(2, len(caches), caches)

    def test_passes_arguments_input_and_exit_status_through(self):
        with self.wrapped("print(sys.argv[1:], sys.stdin.read()); sys.exit(124)",
                          "a b", "", "*", "--flag='x'") as (child, _, _):
            self.assertEqual((124, "['a b', '', '*', \"--flag='x'\"] input\n", ""),
                             self.finish(child, "input"))
        self.assert_nothing_left()

    def test_the_helper_holds_nothing_of_the_test(self):
        inherited, other_end = os.pipe()
        self.addCleanup(os.close, inherited)
        self.addCleanup(os.close, other_end)
        with self.wrapped("", pass_fds=(inherited,)) as (child, cache, _):
            helper, = _readers_of(cache / "alive")
            self.assertIn(inherited, _descriptors(child.pid))
            self.assertEqual({0: str(cache / "alive"), 1: "/dev/null", 2: "/dev/null"},
                             _descriptors(helper))
            self.assertEqual("/", os.readlink(f"/proc/{helper}/cwd"))
            self.assertEqual(child.pid, os.getpgid(child.pid))
            self.assertNotEqual(child.pid, os.getpgid(helper))
            self.finish(child)

    def test_leaves_the_variables_of_the_caller_alone(self):
        names = ("root", "room", "dir", "alive", "fd")
        code = f"print([os.environ.get(name) for name in {names}])"
        with self.wrapped(code, **{name: "mine" for name in names}) as (child, _, _):
            self.assertEqual((0, f"{['mine'] * len(names)}\n", ""), self.finish(child))

    def test_a_signal_ends_the_test_itself_and_the_directory_still_goes(self):
        for number in (signal.SIGHUP, signal.SIGQUIT, signal.SIGTERM, signal.SIGKILL):
            for send in (os.kill, os.killpg):
                with self.subTest(signal=number.name, send=send.__name__):
                    with self.wrapped("signal.pause()") as (child, _, _):
                        send(child.pid, number)
                        self.assertEqual(-number, child.wait(timeout=HANG_GUARD_SECONDS))
                    self.assert_nothing_left()

    def test_a_forked_process_keeps_the_directory_after_the_test_ends(self):
        # The helper waits for the last write end of its pipe to close, so a forked process that
        # holds one keeps the directory.
        code = ("if os.fork() == 0:\n"
                "  sys.stdin.read()\n"
                "  held = [os.readlink(f.path) for f in os.scandir('/proc/self/fd')\n"
                "          if os.path.exists(f.path)]\n"
                "  print(os.path.isdir(cache), cache + '/alive' in held, flush=True)\n")
        with self.wrapped(code) as (child, _, helper):
            child.stdin.write("\n")
            child.stdin.flush()
            self.assertEqual(0, child.wait(timeout=HANG_GUARD_SECONDS))
            # Gives a wrong helper time to act. A correct one passes however long this takes.
            self.assertFalse(_ended(helper, 0.5), "the helper did not wait for the forked process")
            self.assertEqual((0, "True True\n", ""), self.finish(child))
        self.assert_nothing_left()

    def test_adds_no_child_process_to_the_test(self):
        code = ("try:\n  print(os.waitpid(-1, 0))\n"
                "except ChildProcessError:\n  print('no child')")
        with self.wrapped(code) as (child, _, _):
            self.assertEqual((0, "no child\n", ""), self.finish(child))

    def run_unwrapped(self, **extra):
        """Exit status, output and errors of code that prints the cache variables it sees."""
        code = ("import os, sys; print(sorted(k for k in os.environ"
                " if k.startswith('MESA_SHADER'))); sys.exit(7)")
        with self.start(code, **extra) as child:
            try:
                output, errors = child.communicate(timeout=HANG_GUARD_SECONDS)
            finally:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(child.pid, signal.SIGKILL)
        return child.returncode, output, errors

    def test_runs_the_test_unchanged_without_a_private_directory(self):
        self.assertEqual((7, "[]\n", ""),
                         self.run_unwrapped(DONNER_DRIVER_CACHE_ROOT=str(self.root / "missing")))
        for tool, script in (("mktemp", "exit 1"), ("mkfifo", "exit 1"), ("stat", "exit 1"),
                             ("stat", "echo '8191*4096'"), ("stat", "echo unknown")):
            with self.subTest(tool=tool, script=script), tempfile.TemporaryDirectory() as tools:
                (Path(tools) / tool).write_text(f"#!/bin/sh\n{script}\n", encoding="utf-8")
                (Path(tools) / tool).chmod(0o755)
                self.assertEqual((7, "[]\n", ""),
                                 self.run_unwrapped(PATH=f"{tools}:{os.environ['PATH']}"))
                self.assert_nothing_left()

    def test_keeps_a_cache_the_caller_chose(self):
        for name, value in (("MESA_SHADER_CACHE_DIR", "/chosen"),
                            ("MESA_SHADER_CACHE_DISABLE", "true")):
            with self.subTest(variable=name):
                self.assertEqual((7, f"['{name}']\n", ""),
                                 self.run_unwrapped(SHELLOPTS="errexit", **{name: value}))
                self.assert_nothing_left()

    def test_removes_only_old_directories_of_earlier_runs(self):
        two_days_ago = time.time() - 2 * 24 * 3600
        for name, modified in (("donner-driver-cache.old", two_days_ago),
                               ("donner-driver-cache.recent", time.time()),
                               ("other", two_days_ago)):
            (self.root / name / "sub").mkdir(parents=True)
            os.utime(self.root / name, (modified, modified))
        with self.wrapped("") as (child, _, _):
            self.assertEqual((0, "", ""), self.finish(child))
        self.assertEqual(["donner-driver-cache.recent", "other"],
                         sorted(path.name for path in self.root.iterdir()))


if __name__ == "__main__":
    unittest.main(failfast=True)  # Names a hang before the test's own limit.
