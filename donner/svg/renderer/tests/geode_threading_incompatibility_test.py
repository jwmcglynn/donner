"""Verifies that Geode targets require //donner/base:geode_requires_threading when threading is off."""

import re
import sys
import unittest
from pathlib import Path

from python.runfiles import runfiles

_DEFINITIONS_RLOCATION = ""
_EXPECTED_LABELS = []

_BLOCK_RE = re.compile(r"^# (?P<pkg>//donner/[^\n]+)\n(?P<body>.*?)(?=\n# //|\Z)", re.M | re.S)
_NAME_RE = re.compile(r'^\s*name\s*=\s*"(?P<name>[^"]+)"', re.M)
_TARGET_COMPAT_RE = re.compile(
    r"^\s*target_compatible_with\s*=\s*(?P<expr>.*?)(?=^\s*[a-zA-Z_][a-zA-Z0-9_]*\s*=|^\))",
    re.M | re.S,
)
_SELECT_BRANCH_RE = re.compile(
    r'select\(\{\s*'
    r'"(?:@@)?//donner/base:threading_disabled":\s*\[\s*"(?:@@)?//donner/base:geode_requires_threading"\s*,?\s*\]\s*,\s*'
    r'"//conditions:default":\s*\[\s*\]\s*,?\s*'
    r'\}\)',
    re.S,
)


def _parse_rules(build_query_output):
    rules = {}
    for match in _BLOCK_RE.finditer(build_query_output):
        body = match.group("body")
        name_match = _NAME_RE.search(body)
        if name_match is not None:
            rules[f"{match.group('pkg')}:{name_match.group('name')}"] = body
    return rules


def _has_exact_threading_select(rule_body):
    compat_match = _TARGET_COMPAT_RE.search(rule_body)
    return compat_match is not None and _SELECT_BRANCH_RE.search(compat_match.group("expr")) is not None


class GeodeThreadingIncompatibilityTest(unittest.TestCase):

    def test_geode_targets_require_threading_constraint(self):
        location = runfiles.Create().Rlocation(_DEFINITIONS_RLOCATION)
        self.assertIsNotNone(location, f"runfiles missing {_DEFINITIONS_RLOCATION}")
        rules = _parse_rules(Path(location).read_text(encoding="utf-8"))
        self.assertTrue(_EXPECTED_LABELS, "expected at least one Geode target label")
        for label in _EXPECTED_LABELS:
            with self.subTest(target=label):
                self.assertIn(label, rules, f"genquery build output missing {label}")
                self.assertTrue(
                    _has_exact_threading_select(rules[label]),
                    f"{label} must bind //donner/base:threading_disabled to "
                    "[//donner/base:geode_requires_threading] and //conditions:default to [] "
                    "in target_compatible_with",
                )


if __name__ == "__main__":
    _DEFINITIONS_RLOCATION = sys.argv[1]
    _EXPECTED_LABELS.extend(sys.argv[2:])
    unittest.main(argv=sys.argv[:1])
