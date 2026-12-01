"""Pins the shipped default of the threading build setting.

Threading is compiled in unless a build asks otherwise. The default is written in four places:
the module extension's defaults, the configuration repository this module generates from them,
the fallback of the `//donner/base:threading` flag, and the `DONNER_THREADING` option of the
generated CMake build. A change to any of them changes what every consumer gets, so it must come
with this test, the documentation and the design.

The files are read rather than the flag's value, so that a build that sets
`--//donner/base:threading=false` on purpose still runs this test.
"""

import re
import sys
import unittest
from pathlib import Path

from python.runfiles import runfiles

_UPDATE = ("the shipped default of //donner/base:threading changed; update this test, "
           "docs/building.md and the task scheduler design together")


# Runfiles paths of the module extension, the generated configuration, the flag's BUILD file and
# the CMake generator, in that order, from the test's arguments.
_PATHS = []


def _read(index):
    location = runfiles.Create().Rlocation(_PATHS[index])
    if location is None:
        raise FileNotFoundError(_PATHS[index])
    return Path(location).read_text(encoding="utf-8")


class ThreadingDefaultTest(unittest.TestCase):

    def test_the_module_extension_defaults_to_threading(self):
        defaults = re.search(r"_DEFAULTS = dict\((.*?)\n\)", _read(0), re.S)
        self.assertIsNotNone(defaults, "config/extensions.bzl has no _DEFAULTS")
        self.assertRegex(defaults.group(1), r"\n\s*threading = True,", _UPDATE)

    def test_this_module_is_configured_with_threading(self):
        config = _read(1)
        self.assertRegex(config, r'"threading": True,', _UPDATE)

    def test_the_flag_falls_back_to_threading(self):
        build = _read(2)
        fallback = 'build_setting_default = DONNER_CONFIG.get("threading", True)'
        self.assertIn(fallback, build, _UPDATE)

    def test_the_module_extension_rejects_geode_without_threading(self):
        extension = _read(0)
        self.assertRegex(
            extension,
            r'if\s+cfg\["renderer"\]\s*==\s*"geode"\s+and\s+not\s+cfg\["threading"\]:\s*\n\s*fail\(',
            "config/extensions.bzl must reject renderer='geode' with threading=False",
        )

    def test_the_cmake_option_defaults_to_on(self):
        # The generator writes the option across two string literals; the default follows the
        # description's closing escaped quote.
        option = re.search(r'option\(DONNER_THREADING .*?\\" (ON|OFF)\)', _read(3), re.S)
        self.assertIsNotNone(option, "gen_cmakelists.py writes no DONNER_THREADING option")
        self.assertEqual(option.group(1), "ON", _UPDATE)


if __name__ == "__main__":
    _PATHS.extend(sys.argv[1:5])
    unittest.main(argv=sys.argv[:1] + sys.argv[5:])
