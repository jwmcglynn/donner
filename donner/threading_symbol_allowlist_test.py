"""Keeps the threading symbol check's allow list to its one entry.

`DocumentState` keeps standard mutexes and a condition variable in both builds until the
`Inline` render worker converts them, so `//donner:threading_symbol_check_test` allows those
references in the lock functions of DocumentState.h and nowhere else. This test fails when the allow
list gains another entry, names a function outside DocumentState's lock classes, or allows more
than the mutex and condition-variable rules.
"""

import json
import sys
import unittest
from pathlib import Path

from python.runfiles import runfiles

_ENTRY = "DocumentState"
# The lock classes of donner/svg/DocumentState.h. DocumentWriteAccess is listed because an
# optimized library can inline the gate's functions into its constructor and destructor.
_CLASSES = ("donner::svg::DocumentAccessLock::", "donner::svg::DocumentState::",
            "donner::svg::DocumentWriteAccess::")
_RULES = {"std::mutex", "std::condition_variable"}
_PATH = []


def _allowlist():
    location = runfiles.Create().Rlocation(_PATH[0])
    if location is None:
        raise FileNotFoundError(_PATH[0])
    return json.loads(Path(location).read_text(encoding="utf-8"))


class ThreadingSymbolAllowlistTest(unittest.TestCase):

    def test_only_the_document_state_entry(self):
        self.assertEqual(list(_allowlist()), [_ENTRY],
                         "the threading symbol allow list may hold only the DocumentState entry")

    def test_entry_names_only_document_state_lock_functions(self):
        entry = _allowlist()[_ENTRY]
        for function in entry["functions"]:
            self.assertTrue(function.startswith(_CLASSES), function)
            self.assertNotIn("(", function, "functions are qualified names without parameters")

    def test_entry_allows_only_mutex_and_condition_variable(self):
        self.assertLessEqual(set(_allowlist()[_ENTRY]["rules"]), _RULES)


if __name__ == "__main__":
    _PATH.append(sys.argv.pop(1))
    unittest.main()
