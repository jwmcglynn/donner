"""Runs the threaded parker probe module under Node.

The probe counts its own calls to `emscripten_futex_wait` and `emscripten_futex_wake` on a parker's
word and exits nonzero unless a parked thread slept in exactly one futex wait and was woken by
exactly one futex wake. Emscripten's `std::atomic::wait` polls instead and its `notify_one` does
nothing, so a parker that used them would fail here, as would a wake that wakes nobody.
"""

import os
import re
import shlex
import subprocess
import sys
import unittest

from python.runfiles import runfiles


def _node_runfile(node_path):
    """Maps the toolchain's Node path, which is in an external repository, to its runfiles path."""
    prefix = "external/"
    if not node_path.startswith(prefix):
        raise ValueError("unexpected Node toolchain path: " + node_path)
    return node_path[len(prefix):]


class ParkerFutexProbeTest(unittest.TestCase):
    def test_parker_sleeps_and_wakes_through_the_futex(self):
        r = runfiles.Create()
        node_path = os.environ.get("DONNER_NODE_PATH")
        if not node_path:
            raise AssertionError("DONNER_NODE_PATH is unset; run this test through Bazel")
        glue = [path for path in sys.argv[1:] if path.endswith(".js")]
        self.assertEqual(len(glue), 1, sys.argv[1:])
        env = os.environ.copy()
        env["NODE_OPTIONS"] = shlex.join(
            option for option in shlex.split(env.get("NODE_OPTIONS", "")) if option != "--jitless")
        # Leave the probe time to fail with its own message, but end before Bazel's test timeout
        # so a hang is reported here rather than as an unnamed timeout.
        timeout = max(10, int(os.environ.get("TEST_TIMEOUT", "60")) - 10)
        result = subprocess.run(
            [r.Rlocation(_node_runfile(node_path)), r.Rlocation(glue[0])],
            capture_output=True,
            env=env,
            text=True,
            timeout=timeout,
        )
        transcript = "exit {}\nSTDOUT:\n{}\nSTDERR:\n{}".format(
            result.returncode, result.stdout, result.stderr)
        self.assertEqual(result.returncode, 0, transcript)
        match = re.search(r"^PARKER waits=(\d+) wakes=(\d+) rounds=500$", result.stdout, re.MULTILINE)
        self.assertIsNotNone(match, transcript)
        self.assertEqual((int(match.group(1)), int(match.group(2))), (1, 1), transcript)


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
