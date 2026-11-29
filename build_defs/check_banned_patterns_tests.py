#!/usr/bin/env python3

from __future__ import annotations

import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path

from tools.test_executable_fixtures import ExecutableFixtureDirectory


_CHECKER_PATH = Path(__file__).with_name("check_banned_patterns.py")
_CHECKER_SPEC = importlib.util.spec_from_file_location("check_banned_patterns", _CHECKER_PATH)
assert _CHECKER_SPEC is not None
assert _CHECKER_SPEC.loader is not None
check_banned_patterns = importlib.util.module_from_spec(_CHECKER_SPEC)
_CHECKER_SPEC.loader.exec_module(check_banned_patterns)


def _write_xml_scan_allowlist_files(root: Path) -> None:
    """Create every exempt file, and every allowlisted file with exactly its capped site count."""
    for relative_path in check_banned_patterns._XML_SCAN_EXEMPT_PATHS:
        path = root / relative_path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("", encoding="utf-8")
    for relative_path, cap in check_banned_patterns._XML_SCAN_ALLOWLIST.items():
        path = root / relative_path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(
            "".join(f'void Site{i}(std::string_view s) {{ s.rfind("</"); }}\n' for i in range(cap)),
            encoding="utf-8",
        )


class CheckBannedPatternsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # lint.sh calls a bare python3; resolve it to this test's own runtime.
        cls.executables = ExecutableFixtureDirectory()
        cls.addClassCleanup(cls.executables.cleanup)
        cls.executables.write_python3()

    def _write_source(self, source: str, filename: str = "Example.cc") -> Path:
        temp_dir = Path(tempfile.mkdtemp())
        source_path = temp_dir / "donner" / "base" / filename
        source_path.parent.mkdir(parents=True)
        source_path.write_text(source, encoding="utf-8")
        return source_path

    def _descriptions_for(
        self,
        source: str,
        filename: str = "Example.cc",
        *,
        check_method_complexity: bool = False,
    ) -> list[str]:
        return [
            error[1]
            for error in check_banned_patterns.check_file(
                self._write_source(source, filename),
                check_method_complexity=check_method_complexity,
            )
        ]

    def _descriptions_at_path(self, source: str, relative_path: str) -> list[str]:
        with tempfile.TemporaryDirectory() as temp_dir:
            source_path = Path(temp_dir) / relative_path
            source_path.parent.mkdir(parents=True)
            source_path.write_text(source, encoding="utf-8")
            return [error[1] for error in check_banned_patterns.check_file(source_path)]

    def test_blocks_compositor_using_handoff_policy_as_gpu_capability(self):
        for call in (
            "renderer.requiresTextureSnapshotPresentation()",
            "offscreen->requiresTextureSnapshotPresentation\n ()",
        ):
            with self.subTest(call=call):
                descriptions = self._descriptions_at_path(
                    f"bool canCompose() {{ return {call}; }}\n",
                    "donner/svg/compositor/CompositorControllerRasterize.cc",
                )
                self.assertIn("compositor depends on presentation handoff policy", descriptions)

    def test_blocks_bare_abort_in_browser_runtime_sources(self):
        paths = [
            path + "NewBridge.cc" if path.endswith("/") else path
            for path in check_banned_patterns._NAMED_ABORT_PATHS
        ]
        for call in ("std::abort();", "abort ( );", "::abort();"):
            for path in paths:
                with self.subTest(call=call, path=path):
                    self.assertIn(
                        "bare abort in browser runtime code",
                        self._descriptions_at_path(f"void Fail() {{ {call} }}\n", path),
                    )

    def test_allows_named_aborts_and_bare_aborts_elsewhere(self):
        cases = (
            ("donner/gpu/browser/BrowserGpuOwner.cc",
             'void Fail() { FatalAbort("gpu-owner.stop", {{"stopped", 1}}); }'),
            ("donner/gpu/browser/BrowserGpuOwner.cc",
             '// std::abort();\nconst char* text = "abort()";\n'),
            ("donner/gpu/browser/BrowserGpuOwner.cc", "void Fail() { controller.abort(); }"),
            ("donner/editor/AsyncRenderer.cc", "void Fail() { std::abort(); }"),
        )
        for path, source in cases:
            with self.subTest(path=path, source=source):
                self.assertEqual([], self._descriptions_at_path(source, path))

    def test_allows_compositor_gpu_capability_and_policy_test_fixtures(self):
        cases = (
            ("donner/svg/compositor/CompositorControllerRasterize.cc",
             "bool canCompose() { return renderer.supportsTextureSnapshotCompositing(); }"),
            ("donner/svg/compositor/CompositorController_tests.cc",
             "void test() { ON_CALL(renderer, requiresTextureSnapshotPresentation()); }"),
            ("donner/editor/AsyncRenderer.cc",
             "bool handoff() { return renderer.requiresTextureSnapshotPresentation(); }"),
            ("donner/svg/renderer/RendererGeode.h",
             "bool requiresTextureSnapshotPresentation() const { return false; }"),
        )
        for path, source in cases:
            with self.subTest(path=path):
                self.assertEqual([], self._descriptions_at_path(source, path))

    def test_compositor_policy_guard_ignores_comments_and_strings(self):
        self.assertEqual([], self._descriptions_at_path(
            '// renderer.requiresTextureSnapshotPresentation();\n'
            'const char* name = "requiresTextureSnapshotPresentation()";\n',
            "donner/svg/compositor/CompositorControllerRasterize.cc",
        ))

    _XML_SCAN = "hand-rolled XML markup scan"

    def test_blocks_markup_literal_searches_in_production_code(self):
        for statement in (
            'auto pos = source.rfind("</svg>");',
            'auto pos = source.find("</", start);',
            'bool comment = text.starts_with("<!--");',
            'bool cdata = text.starts_with("<![CDATA[");',
            'bool pi = text.starts_with("<?");',
            'bool root = svg.find("<svg") != npos;',
            "auto end = source.find('>', start);",
            "auto open = source.rfind('<', idPos);",
            'bool group = source.compare(scan, 2, "<g") == 0;',
            'bool ref = value.compare(i, 5, "url(#") == 0;',
            'auto end = text.find("-->");',
            'bool close = StringUtils::EndsWith(text, "/>");',
            "auto it = std::find(begin, end, '>');",
            "auto open = text.find(L'<');",
            'auto pos = text.find(std::string_view("</"));',
            'auto pos = text.find(std::string_view{"</"}, start);',
            'auto pos = text.find(RcString("<svg"), start);',
            'bool open = text.starts_with("<");',
        ):
            with self.subTest(statement=statement):
                descriptions = self._descriptions_at_path(
                    f"void Scan() {{ {statement} }}\n", "donner/editor/NewScanner.cc"
                )
                self.assertEqual([self._XML_SCAN], descriptions)

    def test_allows_non_markup_searches_emission_and_comments(self):
        for statement in (
            "auto pos = name.find(':');",
            'auto pos = text.find("->");',
            "bool ok = text.ends_with(')');",
            'std::string tag = "</" + name + ">";',
            'out << "<svg" << attrs << ">";',
            '// source.rfind("</svg>") would be wrong here.',
            "/* text.find('>') */",
            'const char* hint = "use find(\\"<svg\\") carefully";',
            "int million = 1'000'000; auto pos = name.find(':');",
            'const char* doc = R"(text.find("<svg"))";',
            'bool le = op.compare("<=") == 0;',
            'auto shift = text.find("<<");',
            'auto angle = text.find_first_of("<>");',
            'auto pos = text.find(Wrap("</"));',
        ):
            with self.subTest(statement=statement):
                self.assertEqual([], self._descriptions_at_path(
                    f"void Scan() {{ {statement} }}\n", "donner/editor/NewScanner.cc"
                ))

    def test_markup_scan_exempts_tests_and_the_scanners_themselves(self):
        scan = 'void Scan() { auto pos = source.rfind("</svg>"); }\n'
        for path in (
            "donner/editor/tests/Scanner_tests.cc",
            "donner/base/xml/tests/XMLHelpers.h",
            "donner/editor/Scanner_fuzzer.cc",
            "tools/svg_suite/vdiff/Csv_tests.cpp",
            "donner/base/xml/XMLParser.cc",
            "donner/base/xml/XMLTokenizer.h",
            "donner/css/parser/details/Tokenizer.cc",
        ):
            with self.subTest(path=path):
                self.assertEqual([], self._descriptions_at_path(scan, path))

    def test_markup_scan_allowlist_caps_preexisting_sites(self):
        path = "donner/editor/StrokeMarkerPrefabs.cc"
        self.assertEqual(1, check_banned_patterns._XML_SCAN_ALLOWLIST[path])
        one_site = 'bool Ref(std::string_view r) { return r.starts_with("url(#"); }\n'
        self.assertEqual([], self._descriptions_at_path(one_site, path))

        two_sites = one_site + 'bool Close(std::string_view r) { return r.find("</") == 0; }\n'
        self.assertEqual(
            [f"{self._XML_SCAN} (2 sites, allowlist cap 1)"] * 2,
            self._descriptions_at_path(two_sites, path),
        )

    def test_markup_scan_allowlist_rejects_a_stale_cap(self):
        one_site = 'bool Ref(std::string_view r) { return r.starts_with("url(#"); }\n'
        cases = (
            ("donner/editor/StrokeMarkerPrefabs.cc", "void Unused() {}\n",
             "stale hand-rolled XML markup scan allowlist cap (0 sites, allowlist cap 1)",
             "remove this file's entry"),
            ("donner/editor/DocumentSyncController.cc", one_site,
             "stale hand-rolled XML markup scan allowlist cap (1 sites, allowlist cap 2)",
             "lower this file's cap to 1"),
        )
        for path, source, description, action in cases:
            with self.subTest(path=path):
                with tempfile.TemporaryDirectory() as temp_dir:
                    source_path = Path(temp_dir) / path
                    source_path.parent.mkdir(parents=True)
                    source_path.write_text(source, encoding="utf-8")
                    errors = check_banned_patterns.check_file(source_path)
                self.assertEqual([description], [error[1] for error in errors])
                self.assertIn(action, errors[0][2])

    def _run_checker_requiring_allowlisted_files(self, missing: str | None):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            _write_xml_scan_allowlist_files(root)
            if missing:
                (root / missing).unlink()
            return subprocess.run(
                [sys.executable, str(_CHECKER_PATH), "--require-allowlisted-files",
                 "donner/editor/FocusView.cc"],
                cwd=root, check=False, capture_output=True, text=True,
            )

    def test_markup_scan_allowlist_entries_must_name_existing_files(self):
        present = self._run_checker_requiring_allowlisted_files(None)
        self.assertEqual(0, present.returncode, present.stdout + present.stderr)

        missing = "donner/editor/XmlAutocomplete.cc"
        completed = self._run_checker_requiring_allowlisted_files(missing)
        self.assertEqual(1, completed.returncode, completed.stdout)
        self.assertIn(f"{missing}: listed in _XML_SCAN_ALLOWLIST but does not exist",
                      completed.stdout)

    def test_lint_rejects_allowlist_entry_for_missing_file(self):
        missing = "donner/editor/XmlAutocomplete.cc"
        completed = self._run_lint_in_git_repo(
            current_decision_points=10, provide_origin_main=True,
            missing_allowlisted_file=missing,
        )
        self.assertNotEqual(0, completed.returncode)
        self.assertIn(f"{missing}: listed in _XML_SCAN_ALLOWLIST but does not exist",
                      completed.stdout)

    def _invalid_entries(self, allowlist, exempt_paths=None):
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            _write_xml_scan_allowlist_files(root)
            (root / "donner/editor/lowercase.cc").write_text("", encoding="utf-8")
            exempt = exempt_paths
            if exempt is None:
                exempt = check_banned_patterns._XML_SCAN_EXEMPT_PATHS
            module = check_banned_patterns
            with mock.patch.dict(module._XML_SCAN_ALLOWLIST, allowlist, clear=True), \
                 mock.patch.object(module, "_XML_SCAN_EXEMPT_PATHS", exempt):
                return module._invalid_xml_scan_list_entries(root)

    def test_markup_scan_list_entries_must_be_positive_normalized_and_exact(self):
        self.assertEqual([], self._invalid_entries({"donner/editor/FocusView.cc": 2}))
        cases = {
            "donner/editor/FocusView.cc": (0, "cap 0; remove the entry, a cap must be positive"),
            "./donner/editor/FocusView.cc": (2, "is not a normalized repository-relative path"),
            "donner\\editor\\FocusView.cc": (2, "is not a normalized repository-relative path"),
            "donner/editor/../editor/FocusView.cc": (
                2, "is not a normalized repository-relative path"),
            "donner/editor/LowerCase.cc": (
                2, "does not exist; remove the entry or move it to the new path"),
            "donner/Editor/FocusView.cc": (
                2, "does not exist; remove the entry or move it to the new path"),
            "Donner/editor/FocusView.cc": (
                2, "does not exist; remove the entry or move it to the new path"),
        }
        for path, (cap, problem) in cases.items():
            with self.subTest(path=path):
                problems = self._invalid_entries({path: cap})
                self.assertEqual(1, len(problems), problems)
                self.assertIn(problem, problems[0])
                self.assertTrue(problems[0].startswith(path + ": "), problems[0])

    def test_markup_scan_exempt_paths_must_name_existing_files(self):
        problems = self._invalid_entries(
            {}, exempt_paths=("donner/base/xml/XMLParser.cc", "donner/base/xml/Gone.cc")
        )
        self.assertEqual(
            ["donner/base/xml/Gone.cc: listed in _XML_SCAN_EXEMPT_PATHS but does not exist; "
             "remove the entry or move it to the new path"],
            problems,
        )

    def test_lint_on_explicit_paths_ignores_missing_allowlisted_file(self):
        completed = self._run_lint_in_git_repo(
            current_decision_points=10, provide_origin_main=True,
            missing_allowlisted_file="donner/editor/XmlAutocomplete.cc",
            lint_args=("donner/base/Example.cc",),
        )
        self.assertEqual(0, completed.returncode, completed.stdout + completed.stderr)
        self.assertNotIn("_XML_SCAN_ALLOWLIST", completed.stdout)

    def test_markup_scan_suppression_must_name_an_exception(self):
        scan = 'auto pos = source.rfind("</", end);'
        named = "// NOLINT(banned_patterns: xml-scan dirty-range-fallback)"
        self.assertEqual([], self._descriptions_at_path(
            f"void Scan() {{\n  {scan}  {named}\n}}\n", "donner/editor/NewScanner.cc"
        ))
        for marker in (
            "// NOLINT(banned_patterns)",
            "// NOLINT(banned_patterns: xml-scan)",
            "// NOLINT(banned_patterns: xml-scan convenient)",
        ):
            with self.subTest(marker=marker):
                self.assertEqual([self._XML_SCAN], self._descriptions_at_path(
                    f"void Scan() {{\n  {scan}  {marker}\n}}\n", "donner/editor/NewScanner.cc"
                ))

    def test_blocks_typographic_hyphens_and_dashes_in_comments_and_strings(self):
        descriptions = self._descriptions_for(
            '// A comment with a non-breaking hyphen: \u2011\n'
            '// A comment with an em dash: \u2014\n'
            'const char* range = "10\u201320";\n'
        )

        self.assertTrue(any("non-breaking hyphen (U+2011" in desc for desc in descriptions))
        self.assertTrue(any("em dash (U+2014 EM DASH)" in desc for desc in descriptions))
        self.assertTrue(any("en dash (U+2013 EN DASH)" in desc for desc in descriptions))

    def test_blocks_horizontal_bar_with_escape_and_suppression_controls(self):
        descriptions = self._descriptions_for(
            '// A comment with a horizontal bar: \u2015\n'
        )

        self.assertTrue(
            any("horizontal bar (U+2015 HORIZONTAL BAR)" in desc for desc in descriptions)
        )

        # An escaped code point is ASCII source text and must not trigger.
        self.assertEqual(
            [],
            self._descriptions_for('const char* bar = "\\u2015";\n'),
        )

        # An explicit suppression still applies to the new diagnostic.
        self.assertEqual(
            [],
            self._descriptions_for(
                '// A comment with a horizontal bar: \u2015  // NOLINT(banned_patterns)\n'
            ),
        )

    def test_blocks_smart_quotes(self):
        descriptions = self._descriptions_for(
            '// Smart single quotes: \u2018value\u2019\n'
            'const char* text = "\u201cvalue\u201d";\n'
        )

        self.assertEqual(4, len([desc for desc in descriptions if "smart quote" in desc]))

    def test_blocks_hidden_unicode_whitespace(self):
        descriptions = self._descriptions_for(
            "int before\u00a0= 1;\n"
            "int after\u200b= 2;\n"
        )

        self.assertTrue(any("U+00A0 NO-BREAK SPACE" in desc for desc in descriptions))
        self.assertTrue(any("U+200B ZERO WIDTH SPACE" in desc for desc in descriptions))

    def test_blocks_raw_unicode_in_script_sources_without_cpp_rules(self):
        descriptions = self._descriptions_for(
            "# Python comment with a smart quote: \u2019\n"
            "text = 'long long in a Python string should not trigger the C++ rule'\n",
            filename="formatter.py",
        )

        self.assertEqual(1, len(descriptions))
        self.assertIn("smart quote", descriptions[0])

    def test_allows_other_intentional_unicode_literals(self):
        descriptions = self._descriptions_for(
            'const char* arrow = "\u2192";\n'
            'const char* star = "\u2731";\n'
            'const char* multiply = "\u00d7";\n'
        )

        self.assertEqual([], descriptions)

    def test_directory_scan_excludes_dependencies_and_generated_trees(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            source_root = Path(temp_dir) / "donner"
            source_root.mkdir()
            checked_source = source_root / "Example.cc"
            checked_source.write_text("int example;\n", encoding="utf-8")

            for excluded_directory in ("node_modules", "third_party", "bazel-generated", ".git"):
                dependency_source = source_root / excluded_directory / "dependency.js"
                dependency_source.parent.mkdir()
                dependency_source.write_text("// dependency\n", encoding="utf-8")

            self.assertEqual(
                [checked_source],
                check_banned_patterns._iter_source_files([source_root]),
            )

    def test_complexity_keeps_functions_separate_after_character_literals(self):
        source = """void first(char value) {
  if (value == '{') {}
  if (value == '\"') {}
}
void second(int value) {
  if (value == 1) {}
}
"""
        stripped = check_banned_patterns._strip_comments_and_strings(source)
        self.assertEqual(
            {"first(char value)": 2, "second(int value)": 1},
            check_banned_patterns._method_complexities(stripped),
        )

    def test_quoted_literals_preserve_numeric_separators(self):
        source = r"""int count = 1'000'000;
char8_t brace = u8'{';
char16_t quote = u'\'';
wchar_t slash = L'\\';
const char* text = "it's quoted";
"""
        stripped = check_banned_patterns._strip_comments_and_strings(source)
        self.assertIn("1'000'000", stripped)
        self.assertNotIn("u8'", stripped)
        self.assertNotIn("u'", stripped)
        self.assertNotIn("L'", stripped)
        self.assertNotIn("it's quoted", stripped)
        self.assertEqual(source.count("\n"), stripped.count("\n"))

    def test_blocks_methods_above_the_local_complexity_limit(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        descriptions = self._descriptions_for(
            "void Example::run(int value) {\n" + branches + "\n}\n",
            check_method_complexity=True,
        )

        self.assertIn("complex method (11 decision points; limit 10)", descriptions)

    def test_blocks_inline_free_functions_above_the_local_complexity_limit(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        source = "namespace example {\ninline bool check(int value) {\n" + branches + "\n} }\n"
        self.assertIn(
            "complex method (11 decision points; limit 10)",
            self._descriptions_for(source, check_method_complexity=True),
        )

    def test_free_function_baseline_preserves_unchanged_debt(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        baseline = "namespace example {\ninline bool check(int value) {\n" + branches + "\n} }\n"
        path = self._write_source("#include <array>\n" + baseline)
        self.assertEqual([], check_banned_patterns.check_file(
            path, check_method_complexity=True,
            method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(baseline),
        ))

    def test_free_function_baseline_rejects_growth(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        prefix = "namespace example {\ninline bool check(int value) {\n"
        baseline = prefix + branches + "\n} }\n"
        path = self._write_source(prefix + branches + "\nif (value < 0) { return false; }\n} }\n")
        errors = check_banned_patterns.check_file(
            path, check_method_complexity=True,
            method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(baseline),
        )
        self.assertIn("complex method (12 decision points; limit 10)", [e[1] for e in errors])

    def test_free_function_baseline_keeps_namespaces_distinct(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        body = "\ninline bool check(int value) {\n" + branches + "\n} }\n"
        baseline = "namespace first {" + body
        path = self._write_source(baseline + "namespace second {" + body)
        errors = check_banned_patterns.check_file(
            path, check_method_complexity=True,
            method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(baseline),
        )
        self.assertEqual(1, len(errors))
        self.assertIn("complex method (11 decision points; limit 10)", errors[0][1])

    def test_function_like_test_macros_are_not_free_functions(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        source = "TEST(Example, Checks) {\n" + branches + "\n}\n"
        self.assertEqual([], self._descriptions_for(source, check_method_complexity=True))

    def test_blocks_inline_methods_above_the_local_complexity_limit(self):
        branches = "\n".join(
            f"    if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        descriptions = self._descriptions_for(
            "struct Example {\n  void run(int value) {\n" + branches + "\n  }\n};\n",
            check_method_complexity=True,
        )

        self.assertIn("complex method (11 decision points; limit 10)", descriptions)

    def test_blocks_inline_method_that_worsens_baseline_debt(self):
        baseline_branches = "\n".join(
            f"    if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        current_branches = "\n".join(
            f"    if (value == {index}) {{ value += {index}; }}" for index in range(12)
        )
        baseline = "struct Example {\n  void run(int value) {\n" + baseline_branches + "\n  }\n};\n"
        current = "struct Example {\n  void run(int value) {\n" + current_branches + "\n  }\n};\n"
        source_path = self._write_source(current)
        descriptions = [
            error[1]
            for error in check_banned_patterns.check_file(
                source_path,
                check_method_complexity=True,
                method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(
                    baseline
                ),
            )
        ]

        self.assertIn("complex method (12 decision points; limit 10)", descriptions)

    def test_inline_baseline_debt_does_not_exempt_another_class(self):
        branches = "\n".join(
            f"    if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        baseline = "struct A {\n  void run(int value) {\n" + branches + "\n  }\n};\n"
        current = baseline + "struct B {\n  void run(int value) {\n" + branches + "\n  }\n};\n"
        source_path = self._write_source(current)
        descriptions = [
            error[1]
            for error in check_banned_patterns.check_file(
                source_path,
                check_method_complexity=True,
                method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(
                    baseline
                ),
            )
        ]

        self.assertEqual(1, descriptions.count("complex method (11 decision points; limit 10)"))

    def test_inline_baseline_debt_uses_complete_scope_chain(self):
        branches = "\n".join(
            f"      if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        method = "    void run(int value) {\n" + branches + "\n    }\n"
        baseline = "namespace n1 { struct Outer { struct Nested {\n" + method + "}; }; }\n"
        current = (
            baseline
            + "namespace n2 { struct Outer { struct Nested {\n"
            + method
            + "}; }; }\n"
        )
        source_path = self._write_source(current)
        descriptions = [
            error[1]
            for error in check_banned_patterns.check_file(
                source_path,
                check_method_complexity=True,
                method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(
                    baseline
                ),
            )
        ]

        self.assertEqual(1, descriptions.count("complex method (11 decision points; limit 10)"))

    def test_unnamed_namespace_baseline_survives_include_changes(self):
        branches = "\n".join(
            f"    if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        baseline = "namespace {\nstruct Example {\n  void run(int value) {\n" + branches + "\n} }; }\n"
        for prefix in ("#include <array>\n", "int unrelated = 0;\n"):
            with self.subTest(prefix=prefix):
                source_path = self._write_source(prefix + baseline)
                errors = check_banned_patterns.check_file(
                    source_path,
                    check_method_complexity=True,
                    method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(
                        baseline
                    ),
                )
                self.assertEqual([], errors)

    def test_unnamed_namespace_identity_keeps_enclosing_namespaces_distinct(self):
        branches = "\n".join(
            f"    if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        body = "namespace {\nstruct Example {\n  void run(int value) {\n" + branches + "\n} }; }\n"
        baseline = "namespace first { " + body + "}\n"
        current = "#include <array>\n" + baseline + "namespace second { " + body + "}\n"
        source_path = self._write_source(current)
        errors = check_banned_patterns.check_file(
            source_path,
            check_method_complexity=True,
            method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(baseline),
        )
        self.assertEqual(1, len(errors))
        self.assertIn("complex method (11 decision points; limit 10)", errors[0][1])

    def test_unnamed_namespace_still_rejects_increased_complexity(self):
        branches = "\n".join(
            f"    if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        prefix = "namespace {\nstruct Example {\n  void run(int value) {\n"
        suffix = "\n} }; }\n"
        baseline = prefix + branches + suffix
        current = "#include <array>\n" + prefix + branches + "\nif (value < 0) { return; }" + suffix
        source_path = self._write_source(current)
        errors = check_banned_patterns.check_file(
            source_path,
            check_method_complexity=True,
            method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(baseline),
        )
        self.assertEqual(1, len(errors))
        self.assertIn("complex method (12 decision points; limit 10)", errors[0][1])

    def test_allows_methods_at_the_local_complexity_limit(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(10)
        )
        descriptions = self._descriptions_for(
            "void Example::run(int value) {\n" + branches + "\n}\n",
            check_method_complexity=True,
        )

        self.assertNotIn("complex method", "\n".join(descriptions))

    def test_allows_preexisting_complex_method_from_baseline(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        source = "void Example::run(int value) {\n" + branches + "\n}\n"
        source_path = self._write_source(source)
        descriptions = [
            error[1]
            for error in check_banned_patterns.check_file(
                source_path,
                check_method_complexity=True,
                method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(
                    source
                ),
            )
        ]

        self.assertNotIn("complex method", "\n".join(descriptions))

    def test_blocks_new_complex_method_against_simple_baseline(self):
        current_branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        baseline_branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(10)
        )
        source_path = self._write_source(
            "void Example::run(int value) {\n" + current_branches + "\n}\n"
        )
        descriptions = [
            error[1]
            for error in check_banned_patterns.check_file(
                source_path,
                check_method_complexity=True,
                method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(
                    "void Example::run(int value) {\n" + baseline_branches + "\n}\n"
                ),
            )
        ]

        self.assertIn("complex method (11 decision points; limit 10)", descriptions)

    def test_blocks_preexisting_complex_method_that_gets_worse(self):
        baseline_branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        current_branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(12)
        )
        source_path = self._write_source(
            "void Example::run(int value) {\n" + current_branches + "\n}\n"
        )
        descriptions = [
            error[1]
            for error in check_banned_patterns.check_file(
                source_path,
                check_method_complexity=True,
                method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(
                    "void Example::run(int value) {\n" + baseline_branches + "\n}\n"
                ),
            )
        ]

        self.assertIn("complex method (12 decision points; limit 10)", descriptions)

    def test_complex_baseline_overload_does_not_exempt_new_overload(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        baseline = "void Example::run(int value) {\n" + branches + "\n}\n"
        current = baseline + "void Example::run(double value) {\n" + branches + "\n}\n"
        source_path = self._write_source(current)
        descriptions = [
            error[1]
            for error in check_banned_patterns.check_file(
                source_path,
                check_method_complexity=True,
                method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(
                    baseline
                ),
            )
        ]

        self.assertEqual(1, descriptions.count("complex method (11 decision points; limit 10)"))

    def test_const_baseline_overload_does_not_exempt_nonconst_overload(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        baseline = "void Example::run(int value) const {\n" + branches + "\n}\n"
        current = baseline + "void Example::run(int value) {\n" + branches + "\n}\n"
        source_path = self._write_source(current)
        descriptions = [
            error[1]
            for error in check_banned_patterns.check_file(
                source_path,
                check_method_complexity=True,
                method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(
                    baseline
                ),
            )
        ]

        self.assertEqual(1, descriptions.count("complex method (11 decision points; limit 10)"))

    def test_lvalue_baseline_overload_does_not_exempt_rvalue_overload(self):
        branches = "\n".join(
            f"  if (value == {index}) {{ value += {index}; }}" for index in range(11)
        )
        baseline = "void Example::run(int value) & {\n" + branches + "\n}\n"
        current = baseline + "void Example::run(int value) && {\n" + branches + "\n}\n"
        source_path = self._write_source(current)
        descriptions = [
            error[1]
            for error in check_banned_patterns.check_file(
                source_path,
                check_method_complexity=True,
                method_complexity_baseline=check_banned_patterns._strip_comments_and_strings(
                    baseline
                ),
            )
        ]

        self.assertEqual(1, descriptions.count("complex method (11 decision points; limit 10)"))

    def _run_lint_in_git_repo(
        self,
        *,
        current_decision_points: int,
        provide_origin_main: bool,
        diverged_target: bool = False,
        unrelated_target: bool = False,
        python_growth: bool = False,
        missing_allowlisted_file: str | None = None,
        lint_args: tuple[str, ...] = (),
    ) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as temp_dir:
            repo = Path(temp_dir)
            (repo / "build_defs").mkdir()
            (repo / "tools").mkdir()
            (repo / "donner" / "base").mkdir(parents=True)
            (repo / "examples").mkdir()
            (repo / "benchmarks").mkdir()
            shutil.copy2(_CHECKER_PATH, repo / "build_defs" / "check_banned_patterns.py")
            shutil.copy2(
                Path(__file__).resolve().parents[1] / "tools" / "lint.sh",
                repo / "tools" / "lint.sh",
            )
            shutil.copy2(
                Path(__file__).resolve().parents[1] / "tools" / "check_python_quality.py",
                repo / "tools" / "check_python_quality.py",
            )
            # These cases isolate complexity-baseline behavior. The brace regression runs
            # the real formatter separately; keep this temporary repository tool-agnostic.
            formatter = repo / "tools" / "fake-clang-format"
            formatter.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            formatter.chmod(0o755)

            def write_source(decision_points: int) -> None:
                branches = "\n".join(
                    f"  if (value == {index}) {{ value += {index}; }}"
                    for index in range(decision_points)
                )
                (repo / "donner" / "base" / "Example.cc").write_text(
                    "void Example::run(int value) {\n" + branches + "\n}\n",
                    encoding="utf-8",
                )
                # Exercise the real Python consumer of the same baseline too.
                python_branches = "".join(
                    f"    if value == {index}:\n        value += {index}\n"
                    for index in range(decision_points + 6)
                )
                (repo / "example.py").write_text(
                    "def run(value):\n" + python_branches + "    return value\n",
                    encoding="utf-8",
                )

            subprocess.run(["git", "init", "-b", "main"], cwd=repo, check=True, capture_output=True)
            subprocess.run(
                ["git", "config", "user.email", "lint-test@example.invalid"],
                cwd=repo,
                check=True,
            )
            subprocess.run(
                ["git", "config", "user.name", "Lint Test"], cwd=repo, check=True
            )
            _write_xml_scan_allowlist_files(repo)
            if missing_allowlisted_file:
                (repo / missing_allowlisted_file).unlink()
            write_source(10)
            subprocess.run(["git", "add", "."], cwd=repo, check=True)
            subprocess.run(
                ["git", "commit", "-m", "baseline"], cwd=repo, check=True, capture_output=True
            )
            if provide_origin_main:
                subprocess.run(
                    ["git", "update-ref", "refs/remotes/origin/main", "HEAD"],
                    cwd=repo,
                    check=True,
                )
            if diverged_target:
                # The feature retains inherited debt while the target independently reduces it.
                write_source(11)
                subprocess.run(["git", "add", "."], cwd=repo, check=True)
                subprocess.run(
                    ["git", "commit", "-m", "inherited debt"],
                    cwd=repo, check=True, capture_output=True,
                )
                baseline = subprocess.check_output(
                    ["git", "rev-parse", "HEAD"], cwd=repo, text=True
                ).strip()
                write_source(1)
                subprocess.run(["git", "add", "."], cwd=repo, check=True)
                subprocess.run(
                    ["git", "commit", "-m", "target reduction"],
                    cwd=repo, check=True, capture_output=True,
                )
                subprocess.run(
                    ["git", "update-ref", "refs/remotes/origin/main", "HEAD"],
                    cwd=repo, check=True,
                )
                subprocess.run(
                    ["git", "checkout", "--detach", baseline],
                    cwd=repo, check=True, capture_output=True,
                )
            if unrelated_target:
                tree = subprocess.check_output(
                    ["git", "rev-parse", "HEAD^{tree}"], cwd=repo, text=True
                ).strip()
                unrelated = subprocess.check_output(
                    ["git", "commit-tree", tree, "-m", "unrelated target"], cwd=repo, text=True
                ).strip()
                subprocess.run(
                    ["git", "update-ref", "refs/remotes/origin/main", unrelated],
                    cwd=repo, check=True,
                )
            write_source(current_decision_points)
            if diverged_target:
                with (repo / "donner" / "base" / "Example.cc").open("a") as source:
                    source.write("void Example::unrelated() {}\n")
                with (repo / "example.py").open("a") as source:
                    source.write("\ndef unrelated():\n    return 1\n")
            if python_growth:
                python_source = repo / "example.py"
                python_source.write_text(
                    python_source.read_text().replace(
                        "    return value\n", "    if value == 999:\n        value += 999\n    return value\n"
                    ), encoding="utf-8",
                )
            subprocess.run(["git", "add", "."], cwd=repo, check=True)
            subprocess.run(
                ["git", "commit", "--allow-empty", "-m", "candidate"],
                cwd=repo,
                check=True,
                capture_output=True,
            )
            subprocess.run(
                ["git", "checkout", "--detach"], cwd=repo, check=True, capture_output=True
            )

            return subprocess.run(
                [str(repo / "tools" / "lint.sh"), *lint_args],
                cwd=repo,
                env={
                    **os.environ,
                    "DONNER_CLANG_FORMAT": str(formatter),
                    "PATH": f"{self.executables.path}{os.pathsep}{os.environ.get('PATH', '')}",
                },
                check=False,
                capture_output=True,
                text=True,
            )

    def test_lint_checks_detached_branch_diff_against_origin_main(self):
        completed = self._run_lint_in_git_repo(
            current_decision_points=11, provide_origin_main=True
        )

        self.assertNotEqual(0, completed.returncode)
        self.assertIn("complex method (11 decision points; limit 10)", completed.stdout)

    def test_lint_preserves_debt_from_diverged_common_ancestor(self):
        completed = self._run_lint_in_git_repo(
            current_decision_points=11, provide_origin_main=True, diverged_target=True
        )
        self.assertEqual(0, completed.returncode, completed.stdout + completed.stderr)

    def test_lint_rejects_growth_from_diverged_common_ancestor(self):
        completed = self._run_lint_in_git_repo(
            current_decision_points=12, provide_origin_main=True, diverged_target=True
        )
        self.assertNotEqual(0, completed.returncode)
        self.assertIn("complex method (12 decision points; limit 10)", completed.stdout)

    def test_lint_rejects_python_growth_from_diverged_common_ancestor(self):
        completed = self._run_lint_in_git_repo(
            current_decision_points=11, provide_origin_main=True,
            diverged_target=True, python_growth=True,
        )
        self.assertNotEqual(0, completed.returncode)
        self.assertIn("PY-COMPLEXITY", completed.stdout)

    def test_lint_fails_closed_without_common_ancestor(self):
        completed = self._run_lint_in_git_repo(
            current_decision_points=10, provide_origin_main=True, unrelated_target=True
        )
        self.assertNotEqual(0, completed.returncode)
        self.assertIn("no common ancestor with HEAD", completed.stderr)

    def test_lint_fails_closed_without_target_baseline(self):
        completed = self._run_lint_in_git_repo(
            current_decision_points=10, provide_origin_main=False
        )

        self.assertNotEqual(0, completed.returncode)
        self.assertIn("cannot resolve complexity baseline", completed.stderr)


class CommentPlanningReferencesTest(unittest.TestCase):
    def _check_temp(self, suffix: str, content: str):
        with tempfile.TemporaryDirectory() as tmpdir:
            path = Path(tmpdir) / f"sample{suffix}"
            path.write_text(content, encoding="utf-8")
            return check_banned_patterns.check_file(path)

    def test_flags_design_doc_and_milestone_citations_in_cpp_comments(self):
        errors = self._check_temp(
            ".cc",
            "// See docs/design_docs/0049-structured_text_editing.md\n"
            "/* Guard for design 0030 and Milestone 3 (M2.3). */\n"
            "int ok() { return 0; }\n",
        )
        self.assertEqual([line for line, _, _ in errors], [1, 2])
        self.assertIn("design-doc or milestone reference in code comment", errors[0][1])

    def test_flags_citations_in_python_comments_but_ignores_strings(self):
        errors = self._check_temp(
            ".py",
            'DOC_PATH = "docs/design_docs/0049-structured_text_editing.md"\n'
            "# Tracking doc 0031 M2.3\n",
        )
        self.assertEqual([line for line, _, _ in errors], [2])

    def test_allows_unicode_hex_ranges_and_numeric_decimals_in_comments(self):
        errors = self._check_temp(
            ".cc",
            "// Arabic (0600-06FF) and rate ~0.0025-0.0083.\n"
            "int ok() { return 0; }\n",
        )
        self.assertEqual(errors, [])


if __name__ == "__main__":
    unittest.main()
