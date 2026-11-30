"""Runs the editor's task scheduler in a threaded probe module under Node.

The module is built like the editor's: threaded, with `main()` on an application pthread that is
the browser GPU owner, and the editor's futex wait adapter linked in. It prints the scheduler
options, the workers it obtained and the heap the scheduler holds, and fails unless every worker's
sleep took the adapter's pass-through branch and every task ran.

Usage: editor_scheduler_probe_test.py <full|failed-start> <module files>...
In `full` mode every requested worker starts. In `failed-start` mode the module refuses the second
worker's thread start, as an exhausted pool or lost isolation would, and the scheduler must start
with the worker it got.
"""

import os
import re
import shlex
import subprocess
import sys
import unittest

from python.runfiles import runfiles

# The editor build's options, from EditorWasmTaskSchedulerOptions().
_EXPECTED_OPTIONS = {"workers": 2, "stack": 512 * 1024, "deque": 1024, "external": 4096}


def _node_runfile(node_path):
    """Maps the toolchain's Node path, which is in an external repository, to its runfiles path."""
    prefix = "external/"
    if not node_path.startswith(prefix):
        raise ValueError("unexpected Node toolchain path: " + node_path)
    return node_path[len(prefix):]


class EditorSchedulerProbeTest(unittest.TestCase):
    mode = None
    paths = []

    def test_probe(self):
        r = runfiles.Create()
        node_path = os.environ.get("DONNER_NODE_PATH")
        if not node_path:
            raise AssertionError("DONNER_NODE_PATH is unset; run this test through Bazel")
        glue = [path for path in self.paths if path.endswith(".js")]
        self.assertEqual(len(glue), 1, self.paths)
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
        print(transcript)
        self.assertEqual(result.returncode, 0, transcript)

        options = re.search(r"^OPTIONS workers=(\d+) stack=(\d+) deque=(\d+) external=(\d+)$",
                            result.stdout, re.MULTILINE)
        self.assertIsNotNone(options, transcript)
        self.assertEqual(dict(zip(_EXPECTED_OPTIONS, (int(v) for v in options.groups()))),
                         _EXPECTED_OPTIONS, transcript)

        match = re.search(r"^SCHEDULER requested=(\d+) workers=(\d+) heap=(\d+)$", result.stdout,
                          re.MULTILINE)
        self.assertIsNotNone(match, transcript)
        requested, workers, heap = (int(group) for group in match.groups())
        expected_workers = requested if self.mode == "full" else requested - 1
        self.assertEqual(workers, expected_workers, transcript)
        # Each worker's stack comes out of the heap.
        self.assertGreaterEqual(heap, workers * _EXPECTED_OPTIONS["stack"], transcript)

        passthrough = re.search(r"^PASSTHROUGH threads=(\d+)$", result.stdout, re.MULTILINE)
        self.assertIsNotNone(passthrough, transcript)
        self.assertGreaterEqual(int(passthrough.group(1)), workers, transcript)


if __name__ == "__main__":
    EditorSchedulerProbeTest.mode = sys.argv[1]
    EditorSchedulerProbeTest.paths = sys.argv[2:]
    if EditorSchedulerProbeTest.mode not in ("full", "failed-start"):
        raise SystemExit("unknown mode " + EditorSchedulerProbeTest.mode)
    unittest.main(argv=sys.argv[:1])
