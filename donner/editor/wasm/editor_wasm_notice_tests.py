"""Check that the WebAssembly editor's NOTICE attributes the runtime the toolchain links in.

Emscripten links its own support code, musl libc, libc++ (with LLVM libc's number conversion),
libc++abi and compiler-rt statically into every module. No dependency edge reaches them, so the
notice rule cannot discover them from the editor's dependency graph; //third_party/licenses lists
them for this configuration instead. The arguments are the notice text and its manifest, built
with the package's profile on the Emscripten platform.
"""

import json
import pathlib
import sys
import unittest

# Catalog entry name -> a line of that component's own license text.
BUNDLED_RUNTIME = {
    "emscripten": "Emscripten is available under 2 licenses, the MIT license and the",
    "musl": "musl as a whole is licensed under the following standard MIT license:",
    "libcxx": "The libc++ library is dual licensed under both the University of Illinois",
    "libcxxabi": "The libc++abi library is dual licensed under both the University of Illinois",
    "compiler-rt": "The compiler_rt library is dual licensed under both the University of Illinois",
    "llvm-libc": "Copyright (c) 2007-2019 University of Illinois at Urbana-Champaign.",
}


def _argument(suffix):
    matches = [pathlib.Path(argument) for argument in sys.argv[1:] if argument.endswith(suffix)]
    if len(matches) != 1:
        raise ValueError("expected one %s argument, got %s" % (suffix, sys.argv[1:]))
    return matches[0]


class EditorWasmNoticeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        manifest = json.loads(_argument(".json").read_text(encoding="utf-8"))
        cls.entries = {entry["label"].rpartition(":")[2]: entry for entry in manifest["licenses"]}
        cls.notice = _argument(".txt").read_text(encoding="utf-8")

    def test_every_bundled_runtime_component_has_an_entry(self):
        missing = sorted(set(BUNDLED_RUNTIME) - set(self.entries))
        self.assertEqual(missing, [], "the NOTICE lists only %s" % sorted(self.entries))

    def test_runtime_entries_name_one_emscripten_release(self):
        versions = {name: self.entries[name]["package_version"]
                    for name in BUNDLED_RUNTIME if name in self.entries}
        self.assertEqual(len(versions), len(BUNDLED_RUNTIME), versions)
        self.assertEqual(len(set(versions.values())), 1, versions)
        self.assertTrue(all(versions.values()), versions)

    def test_notice_text_carries_each_license(self):
        missing = [name for name, line in BUNDLED_RUNTIME.items() if line not in self.notice]
        self.assertEqual(sorted(missing), [])

    def test_notice_is_built_for_the_emscripten_platform(self):
        # The editor depends on this windowing shim only when it is compiled by Emscripten.
        self.assertIn("emscripten-glfw", self.entries)
        self.assertIn("imgui", self.entries)


if __name__ == "__main__":
    # unittest would treat the file arguments as test names.
    unittest.main(argv=sys.argv[:1])
