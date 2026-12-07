import ast
import json
import os
import subprocess
import sys
import unittest
from pathlib import Path

from darwin_selection import LINUX_ONLY_TAG, darwin_roots, darwin_variants, root_query, variant


def _make_rule(name, rule_class="cc_test", tags=None, target_compatible_with=None,
               selector_compatible_with=None):
    attributes = []
    if tags is not None:
        attributes.append({"name": "tags", "stringListValue": tags})
    if target_compatible_with is not None:
        attributes.append({"name": "target_compatible_with", "stringListValue": target_compatible_with})
    if selector_compatible_with is not None:
        attributes.append({
            "name": "target_compatible_with",
            "selectorList": {
                "elements": [{
                    "entries": selector_compatible_with,
                }],
            },
        })
    return {"name": name, "ruleClass": rule_class, "attribute": attributes}


class DarwinSelectionTests(unittest.TestCase):
    def test_wildcard_removes_manual_roots_before_expanding_suites(self):
        query = root_query(True, "")
        self.assertIn('set("//...")', query)
        self.assertIn(r"attr(tags, '(\[|, )manual(, |\])', $input)", query)
        self.assertIn('union tests($roots)', query)

    def test_affected_selection_preserves_exact_labels(self):
        query = root_query(False, "//:a //pkg:npm+target")
        self.assertIn('set("//:a" "//pkg:npm+target")', query)
        self.assertIn("except attr(tags,", query)
        self.assertIn("package_group|toolchain_type", query)
        self.assertEqual(variant("//pkg:npm+target"), "//pkg:ci_darwin_npm+target")
        self.assertEqual(variant("//:a"), "//:ci_darwin_a")

    def test_third_party_targets_are_dependencies_only_on_darwin(self):
        vendor = ["//third_party:notice", "//third_party/google_fonts:catalog"]
        self.assertEqual(list(darwin_variants(vendor)), [])
        roots = [*vendor, "//donner/svg:renderer", "//third_party_tools:check"]
        self.assertEqual(list(darwin_variants(roots)),
                         ["//donner/svg:ci_darwin_renderer", "//third_party_tools:ci_darwin_check"])

    def test_linux_only_rules_have_no_darwin_counterpart(self):
        rules = [_make_rule("//pkg:plain"), _make_rule("//pkg:tagged", tags=["exclusive"]),
                 _make_rule("//pkg:ci_tsan_plain", tags=["sanitizer_tsan", LINUX_ONLY_TAG])]
        self.assertEqual(list(darwin_roots(rules)), ["//pkg:plain", "//pkg:tagged"])

    def test_incremental_pr_filters_portable_cc_tests_but_keeps_darwin_and_non_cc_tests(self):
        rules = [
            # Portable CPU-only cc_test: skipped when portable_cc_tests=False.
            _make_rule("//donner/svg/properties/tests:properties_tests", "cc_test"),
            # Linux-only rule: always skipped even if it matches a keep rule.
            _make_rule("//donner/gpu/metal:linux_only_test", "cc_test", tags=[LINUX_ONLY_TAG]),
            # Non-cc_test rules: always kept.
            _make_rule("//donner/svg:svg_core", "cc_library"),
            _make_rule("//donner/editor:editor_bin", "cc_binary"),
            _make_rule("//donner/editor:mac_bridge", "objc_library"),
            _make_rule("//tools/ci:darwin_selection_tests", "py_test"),
            _make_rule("//tools:check_script", "sh_test"),
            # cc_test kept by tag.
            _make_rule("//donner/svg/renderer/tests:gpu_test", "cc_test",
                       tags=["resources:local_gpu:1"]),
            _make_rule("//donner/editor/tests:browser_test", "cc_test",
                       tags=["launches-browser"]),
            _make_rule("//donner/editor/tests:wasm_check", "cc_test",
                       tags=["editor-wasm-check"]),
            _make_rule("//donner/editor/tests:desktop_test", "cc_test",
                       tags=["requires_desktop_session"]),
            _make_rule("//donner/gpu/tests:metal_toolchain_test", "cc_test",
                       tags=["requires_metal_toolchain"]),
            _make_rule("//donner/gpu/tests:shader_val_test", "cc_test",
                       tags=["requires_shader_validation"]),
            # cc_test kept by package prefix.
            _make_rule("//donner/gpu/metal:device_tests", "cc_test"),
            _make_rule("//donner/gpu/shader:compiler_tests", "cc_test"),
            _make_rule("//donner/editor/gui:window_tests", "cc_test"),
            _make_rule("//donner/editor/wasm:bridge_tests", "cc_test"),
            _make_rule("//donner/svg/renderer/wasm:canvas_tests", "cc_test"),
            _make_rule("//tools/ci:helper_cc_test", "cc_test"),
            # cc_test kept by target_compatible_with (plain list and select).
            _make_rule("//donner/base:plat_test", "cc_test",
                       target_compatible_with=["@platforms//os:macos"]),
            _make_rule("//donner/base:select_plat_test", "cc_test",
                       selector_compatible_with=[
                           {"label": "@platforms//os:macos", "stringListValue": []},
                       ]),
            # cc_test kept by target name substring.
            _make_rule("//donner/svg/text:coretext_shaper_tests", "cc_test"),
            _make_rule("//donner/base:darwin_path_tests", "cc_test"),
            _make_rule("//donner/base:macos_bundle_tests", "cc_test"),
        ]

        kept_incremental = list(darwin_roots(rules, portable_cc_tests=False))
        self.assertNotIn("//donner/svg/properties/tests:properties_tests", kept_incremental)
        self.assertNotIn("//donner/gpu/metal:linux_only_test", kept_incremental)
        self.assertEqual(kept_incremental, [
            "//donner/svg:svg_core",
            "//donner/editor:editor_bin",
            "//donner/editor:mac_bridge",
            "//tools/ci:darwin_selection_tests",
            "//tools:check_script",
            "//donner/svg/renderer/tests:gpu_test",
            "//donner/editor/tests:browser_test",
            "//donner/editor/tests:wasm_check",
            "//donner/editor/tests:desktop_test",
            "//donner/gpu/tests:metal_toolchain_test",
            "//donner/gpu/tests:shader_val_test",
            "//donner/gpu/metal:device_tests",
            "//donner/gpu/shader:compiler_tests",
            "//donner/editor/gui:window_tests",
            "//donner/editor/wasm:bridge_tests",
            "//donner/svg/renderer/wasm:canvas_tests",
            "//tools/ci:helper_cc_test",
            "//donner/base:plat_test",
            "//donner/base:select_plat_test",
            "//donner/svg/text:coretext_shaper_tests",
            "//donner/base:darwin_path_tests",
            "//donner/base:macos_bundle_tests",
        ])

        # Default (portable_cc_tests=True) preserves backward compatibility and keeps portable cc_test.
        kept_full = list(darwin_roots(rules))
        self.assertIn("//donner/svg/properties/tests:properties_tests", kept_full)
        self.assertNotIn("//donner/gpu/metal:linux_only_test", kept_full)

    def test_cli_variants_respects_incremental_pr_environment(self):
        script = Path(__file__).resolve().with_name("darwin_selection.py")
        jsonl = "\n".join(json.dumps({"rule": rule}) for rule in [
            _make_rule("//donner/svg/properties/tests:properties_tests", "cc_test"),
            _make_rule("//donner/svg:svg_core", "cc_library"),
            _make_rule("//donner/gpu/metal:device_tests", "cc_test"),
        ]) + "\n"

        def run_variants(extra_env):
            env = {k: v for k, v in os.environ.items()
                   if k not in ("GITHUB_EVENT_NAME", "TARGETS_FALLBACK", "TARGETS_AFFECTED")}
            env.update(extra_env)
            proc = subprocess.run([sys.executable, str(script), "variants"],
                                  input=jsonl, text=True, capture_output=True, check=True, env=env)
            return proc.stdout.splitlines()

        # Incremental PR: portable cc_test skipped, cc_library and metal cc_test kept.
        self.assertEqual(
            run_variants({
                "GITHUB_EVENT_NAME": "pull_request",
                "TARGETS_FALLBACK": "false",
                "TARGETS_AFFECTED": "//donner/svg/...",
            }),
            ["//donner/svg:ci_darwin_svg_core", "//donner/gpu/metal:ci_darwin_device_tests"],
        )

        # Fallback PR: full Darwin tests kept.
        full_expected = [
            "//donner/svg/properties/tests:ci_darwin_properties_tests",
            "//donner/svg:ci_darwin_svg_core",
            "//donner/gpu/metal:ci_darwin_device_tests",
        ]
        self.assertEqual(
            run_variants({
                "GITHUB_EVENT_NAME": "pull_request",
                "TARGETS_FALLBACK": "true",
                "TARGETS_AFFECTED": "//donner/svg/...",
            }),
            full_expected,
        )

        # Wildcard //... PR: full Darwin tests kept.
        self.assertEqual(
            run_variants({
                "GITHUB_EVENT_NAME": "pull_request",
                "TARGETS_FALLBACK": "false",
                "TARGETS_AFFECTED": "//...",
            }),
            full_expected,
        )

        # Push event (main): full Darwin tests kept.
        self.assertEqual(
            run_variants({
                "GITHUB_EVENT_NAME": "push",
                "TARGETS_FALLBACK": "false",
                "TARGETS_AFFECTED": "//donner/svg/...",
            }),
            full_expected,
        )

    def test_the_tag_matches_the_darwin_finalizer(self):
        bzl = Path(os.environ["TEST_SRCDIR"], os.environ["TEST_WORKSPACE"], "build_defs/ci_darwin.bzl")
        self.assertIn('LINUX_ONLY_TAG = "%s"' % LINUX_ONLY_TAG, bzl.read_text())

    def test_darwin_variants_copy_shard_counts_unless_tagged_unsharded(self):
        bzl = Path(os.environ["TEST_SRCDIR"], os.environ["TEST_WORKSPACE"], "build_defs/ci_darwin.bzl")
        tree = ast.parse(bzl.read_text(), filename=str(bzl))
        kept = [node for node in tree.body
                if (isinstance(node, ast.FunctionDef) and node.name == "_test_options")
                or (isinstance(node, ast.Assign) and node.targets[0].id == "DARWIN_UNSHARDED_TAG")]
        scope = {}
        exec(compile(ast.Module(body=kept, type_ignores=[]), str(bzl), "exec"), scope)  # noqa: S102
        test_options = scope["_test_options"]

        self.assertEqual(test_options({"size": "large", "shard_count": 8, "tags": []}),
                         {"size": "large", "shard_count": 8})
        self.assertEqual(test_options({"size": "large", "shard_count": 0}),
                         {"size": "large", "shard_count": 0})
        self.assertEqual(test_options({"size": "large", "shard_count": 8,
                                       "tags": [scope["DARWIN_UNSHARDED_TAG"]]}),
                         {"size": "large"})

    def test_empty_or_external_selection_fails_closed(self):
        with self.assertRaises(ValueError):
            root_query(False, "")
        with self.assertRaises(ValueError):
            variant("@other//pkg:name")


if __name__ == "__main__":
    unittest.main()
