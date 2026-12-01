"""Verifies that the threading symbol check's allow list is empty.

All Donner software-path locks, including DocumentState, use donner::Mutex and emit no standard
mutex or condition-variable references when threading is compiled out.
"""

import json
import sys
import unittest
from pathlib import Path

from python.runfiles import runfiles

_PATH = []


def _allowlist():
    location = runfiles.Create().Rlocation(_PATH[0])
    if location is None:
        raise FileNotFoundError(_PATH[0])
    return json.loads(Path(location).read_text(encoding="utf-8"))


class ThreadingSymbolAllowlistTest(unittest.TestCase):

    def test_allowlist_is_empty(self):
        self.assertEqual(_allowlist(), {},
                         "the threading symbol allow list must remain empty")


if __name__ == "__main__":
    _PATH.append(sys.argv.pop(1))
    unittest.main()
