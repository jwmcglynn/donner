"""Check that each standalone renderer WebAssembly package ships a complete Emscripten NOTICE.

Both standalone renderer WebAssembly packages (:test_page for TinySkia and
:geode_browser_test_package for Geode) link the Emscripten runtime statically: Emscripten's own
support code, musl libc, libc++ (with LLVM libc's number conversion), libc++abi, and compiler-rt.
Every variant (software and Geode, with and without text) must package its rendered NOTICE and
attribute both that bundled runtime and the configured C++ and font closure of the module.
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

COMMON_DEPENDENCIES = {
    "entt",
    "harfbuzz-language-data",
    "stb",
    "zlib",
}

TEXT_DEPENDENCIES = {
    "public-sans",
    "sheenbidi",
}

VARIANTS = {
    "software_no_text": {
        "stem": "_notice_software_no_text",
        "notice_label": "//donner/svg/renderer/wasm:_software_wasm_notice",
        "backend_required": {"tiny-skia-cpp"},
        "text": False,
    },
    "software_text": {
        "stem": "_notice_software_text",
        "notice_label": "//donner/svg/renderer/wasm:_software_wasm_notice",
        "backend_required": {"tiny-skia-cpp"},
        "text": True,
    },
    "geode_no_text": {
        "stem": "_notice_geode_no_text",
        "notice_label": "//donner/svg/renderer/wasm:_geode_wasm_notice",
        "backend_required": set(),
        "text": False,
    },
    "geode_text": {
        "stem": "_notice_geode_text",
        "notice_label": "//donner/svg/renderer/wasm:_geode_wasm_notice",
        "backend_required": set(),
        "text": True,
    },
}


def _find_file(paths, filename):
    matches = [path for path in paths if path.name == filename]
    if len(matches) != 1:
        raise ValueError("expected one %s argument, got %s" % (filename, paths))
    return matches[0]


def _load_variant(paths, stem):
    manifest = json.loads(_find_file(paths, stem + ".json").read_text(encoding="utf-8"))
    entries = {entry["label"].rpartition(":")[2]: entry for entry in manifest["licenses"]}
    notice = _find_file(paths, stem + ".txt").read_text(encoding="utf-8")
    labels = {
        line.lstrip("@")
        for line in _find_file(paths, stem + ".labels").read_text(encoding="utf-8").splitlines()
        if line
    }
    return {"manifest": manifest, "entries": entries, "notice": notice, "labels": labels}


class RendererWasmNoticeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        paths = [pathlib.Path(argument) for argument in sys.argv[1:]]
        cls.variants = {
            name: _load_variant(paths, spec["stem"])
            for name, spec in VARIANTS.items()
        }

    def test_every_package_ships_its_configured_notice(self):
        for name, spec in VARIANTS.items():
            labels = self.variants[name]["labels"]
            with self.subTest(variant=name):
                self.assertIn(spec["notice_label"], labels)
                self.assertIn("//third_party/licenses:notice_renderer_wasm", labels)
                self.assertNotIn("//donner/svg/renderer/wasm:fallback_font_notice", labels)
                font_tree = "//third_party/public-sans:public-sans_resource_files"
                if spec["text"]:
                    self.assertIn(font_tree, labels)
                else:
                    self.assertNotIn(font_tree, labels)

    def test_every_bundled_runtime_component_has_an_entry(self):
        for name, data in self.variants.items():
            with self.subTest(variant=name):
                missing = sorted(set(BUNDLED_RUNTIME) - set(data["entries"]))
                self.assertEqual(
                    missing,
                    [],
                    "%s NOTICE lists only %s" % (name, sorted(data["entries"])),
                )

    def test_runtime_entries_name_one_emscripten_release(self):
        all_versions = set()
        for name, data in self.variants.items():
            with self.subTest(variant=name):
                versions = {
                    component: data["entries"][component]["package_version"]
                    for component in BUNDLED_RUNTIME
                    if component in data["entries"]
                }
                self.assertEqual(len(versions), len(BUNDLED_RUNTIME), versions)
                self.assertEqual(len(set(versions.values())), 1, versions)
                self.assertTrue(all(versions.values()), versions)
                all_versions.update(versions.values())
        self.assertEqual(len(all_versions), 1, all_versions)

    def test_notice_text_carries_each_runtime_license(self):
        for name, data in self.variants.items():
            with self.subTest(variant=name):
                missing = [
                    component
                    for component, line in BUNDLED_RUNTIME.items()
                    if line not in data["notice"]
                ]
                self.assertEqual(sorted(missing), [])

    def test_variant_dependencies_match_configured_closure(self):
        for name, spec in VARIANTS.items():
            data = self.variants[name]
            expected = (
                set(BUNDLED_RUNTIME)
                | COMMON_DEPENDENCIES
                | spec["backend_required"]
                | (TEXT_DEPENDENCIES if spec["text"] else set())
            )
            with self.subTest(variant=name):
                self.assertEqual(set(data["entries"]), expected)
                missing_sections = [
                    entry["package_name"]
                    for entry in data["manifest"]["licenses"]
                    if ("\nPackage: %s\n" % entry["package_name"]) not in data["notice"]
                ]
                self.assertEqual(missing_sections, [])
                if spec["text"]:
                    self.assertIn("SIL OPEN FONT LICENSE", data["notice"])
                else:
                    self.assertNotIn("SIL OPEN FONT LICENSE", data["notice"])


if __name__ == "__main__":
    # unittest would treat the file arguments as test names.
    unittest.main(argv=sys.argv[:1])
