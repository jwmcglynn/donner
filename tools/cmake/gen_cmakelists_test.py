"""Unit tests for gen_cmakelists.py.

These tests cover the offline helpers that don't require running bazel
query. That includes the parser/validator helpers plus the opt-in CMake
build-validation helper exercised against synthetic source trees.
"""

import base64
import io
import os
import re
import subprocess
import sys
import tempfile
import textwrap
import unittest
from unittest import mock
from pathlib import Path

# Allow running as either a standalone script or a bazel py_test
_SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(_SCRIPT_DIR))

import gen_cmakelists as g


class BazelStartupArgsTest(unittest.TestCase):
    def tearDown(self):
        g._set_bazel_startup_args([])

    def test_configures_startup_args_before_command(self):
        g._set_bazel_startup_args(["--host_jvm_args=-Xmx4g", "--batch"])
        self.assertEqual(
            g.BAZEL_PREFIX,
            ["bazel", "--host_jvm_args=-Xmx4g", "--batch"],
        )


class NormalizeVersionTest(unittest.TestCase):
    def test_strip_bcr_suffix(self):
        self.assertEqual(g._normalize_version("1.17.0.bcr.2", use_v_prefix=True), "v1.17.0")
        self.assertEqual(g._normalize_version("3.12.0.bcr.1", use_v_prefix=True), "v3.12.0")

    def test_v_prefix_added(self):
        self.assertEqual(g._normalize_version("1.3.2", use_v_prefix=True), "v1.3.2")

    def test_v_prefix_not_added(self):
        self.assertEqual(g._normalize_version("0.2.17", use_v_prefix=False), "0.2.17")

    def test_existing_v_prefix_preserved(self):
        self.assertEqual(g._normalize_version("v3.16.0", use_v_prefix=True), "v3.16.0")

    def test_commit_hash_passthrough(self):
        sha = "1f184d05566b3e25827a1f8e68eb82b9ccf54f3b"
        self.assertEqual(g._normalize_version(sha, use_v_prefix=True), sha)
        self.assertEqual(g._normalize_version(sha, use_v_prefix=False), sha)


class ModuleBazelExtractionTest(unittest.TestCase):
    def test_extracts_known_deps(self):
        versions = g.extract_versions_from_module_bazel()
        # These dependencies must exist in MODULE.bazel with a version.
        # entt is intentionally absent: it is vendored as a git subtree under
        # third_party/entt, so there's no bazel_dep/git_repository block to
        # read. The CMake FetchContent entry comes from _HARDCODED_FETCHCONTENT.
        required = ["googletest", "nlohmann_json", "zlib",
                    "rules_cc", "pixelmatch-cpp17", "sheenbidi"]
        for dep in required:
            self.assertIn(dep, versions, f"Missing dep: {dep}")

    def test_entt_is_hardcoded(self):
        # entt is vendored as a git subtree, so it's not in MODULE.bazel.
        # CMake users get it via _HARDCODED_FETCHCONTENT; Bazel users get the
        # vendored tree via local_repository(path = "third_party/entt").
        versions = g.extract_versions_from_module_bazel()
        self.assertNotIn("entt", versions,
                         "entt should be vendored, not declared as a bazel_dep/git_repository")
        self.assertIn("entt", g._HARDCODED_FETCHCONTENT,
                      "entt must have a hardcoded FetchContent entry")

    def test_woff2_follows_the_bazel_release_archive(self):
        non_bcr = (g._find_module_bazel().parent / "third_party" / "bazel" /
                   "non_bcr_deps.bzl").read_text()
        self.assertRegex(g.woff2_fetchcontent_commit(non_bcr), r"^[0-9a-f]{40}$")

    def test_woff2_rejects_another_release(self):
        archive = ('http_archive(\n    name = "woff2",\n    urls = ["https://github.com/google/'
                   'woff2/archive/refs/tags/%s.tar.gz"],\n)\n')
        self.assertEqual(g.woff2_fetchcontent_commit(archive % g._WOFF2_RELEASE[0]),
                         g._WOFF2_RELEASE[1])
        for source in (archive % "v9.9.9", 'new_git_repository(name = "woff2")'):
            with self.assertRaisesRegex(RuntimeError, "woff2 must be updated"):
                g.woff2_fetchcontent_commit(source)


class FetchContentExternalsTest(unittest.TestCase):
    def test_returns_all_known_deps(self):
        externals = g.get_fetchcontent_externals()
        names = {name for name, _, _ in externals}
        self.assertIn("entt", names)
        self.assertIn("googletest", names)
        self.assertIn("nlohmann_json", names)
        self.assertIn("zlib", names)
        self.assertIn("rules_cc", names)
        self.assertIn("absl", names)  # hardcoded

    def test_all_fetchcontent_revisions_are_immutable_commits(self):
        externals = g.get_fetchcontent_externals()
        for name, url, revision in externals:
            self.assertRegex(revision, r"^[0-9a-f]{40}$", f"{name} is mutable: {revision}")


class ExternalDepManifestTest(unittest.TestCase):
    def test_maps_cmake_target_dependency(self):
        dep = g._resolve_external_dep("@zlib//:z")
        self.assertEqual(dep, g.ExternalDepResolution("target", "zlib"))

    def test_maps_shared_bidi_runtime(self):
        self.assertEqual(
            g._resolve_external_dep("@sheenbidi//:sheenbidi"),
            g.ExternalDepResolution("target", "SheenBidi"),
        )
        self.assertIn("SheenBidi", g._KNOWN_EXTERNAL_TARGETS)

    def test_maps_mask_color_space_without_filter_configuration(self):
        dep = g._resolve_external_dep("@tiny-skia-cpp//src/tiny_skia/filter:color_space")
        self.assertEqual(dep, g.ExternalDepResolution("target", "tiny_skia"))

    def test_maps_system_dependency(self):
        dep = g._resolve_external_dep("@harfbuzz//:harfbuzz")
        self.assertEqual(
            dep,
            g.ExternalDepResolution(
                "system",
                "${HARFBUZZ_LIBRARIES}",
                "${HARFBUZZ_INCLUDE_DIRS}",
            ),
        )

    def test_ignores_toolchain_and_absl_prefix_deps(self):
        self.assertEqual(
            g._resolve_external_dep("@rules_cc//:link_extra_lib"),
            g.ExternalDepResolution("ignore"),
        )
        self.assertEqual(
            g._resolve_external_dep("@@abseil-cpp+//absl/flags:flag"),
            g.ExternalDepResolution("ignore"),
        )

    def test_explicit_absl_mapping_wins_over_prefix_ignore(self):
        dep = g._resolve_external_dep("@com_google_absl//absl/debugging:symbolize")
        self.assertEqual(dep, g.ExternalDepResolution("target", "absl::symbolize"))


class CmakeTargetNameTest(unittest.TestCase):
    def test_root_package(self):
        self.assertEqual(g.cmake_target_name("", "donner"), "donner")

    def test_donner_package(self):
        self.assertEqual(g.cmake_target_name("donner/svg", "svg_core"), "donner_svg_svg_core")

    def test_nested_package(self):
        self.assertEqual(
            g.cmake_target_name("donner/svg/renderer", "renderer"),
            "donner_svg_renderer_renderer",
        )


class CqueryBuildOutputTest(unittest.TestCase):
    def test_parse_configured_cc_library(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            output = textwrap.dedent(
                f"""\
                # {workspace}/donner/svg/renderer/BUILD.bazel:423:18
                cc_library(
                  name = "renderer",
                  srcs = ["//donner/svg/renderer:Renderer.cc", "//donner/svg/renderer:RendererTinySkiaBackend.cc"],
                  copts = ["-I."],
                  hdrs = ["//donner/svg/renderer:Renderer.h"],
                  deps = ["//donner/svg/renderer:renderer_tiny_skia"],
                  include_prefix = "donner/svg/renderer",
                )
                # Rule renderer instantiated at (most recent call last):
                """
            )

            targets = g._parse_cquery_build_output(output, workspace)

        self.assertEqual(len(targets), 1)
        self.assertEqual(targets[0].label, "//donner/svg/renderer:renderer")
        self.assertEqual(targets[0].kind, "cc_library")
        self.assertTrue(targets[0].compatible)
        self.assertEqual(
            targets[0].attrs["srcs"],
            [
                "//donner/svg/renderer:Renderer.cc",
                "//donner/svg/renderer:RendererTinySkiaBackend.cc",
            ],
        )

    def test_parse_incompatible_and_embed_resources_targets(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            output = textwrap.dedent(
                f"""\
                # {workspace}/donner/svg/text/BUILD.bazel:88:18
                cc_library(
                  name = "text_backend_full",
                  target_compatible_with = ["@platforms//:incompatible"],
                  srcs = ["//donner/svg/text:TextBackendFull.cc"],
                )

                # {workspace}/third_party/roboto/BUILD.bazel:3:16
                embed_resources_generate_header(
                  name = "roboto_header_gen",
                  generator_name = "roboto",
                  variable_names = ["kRobotoRegularTtf"],
                  out = "//third_party/roboto:RobotoFont.h",
                )
                """
            )

            targets = g._parse_cquery_build_output(output, workspace)

        self.assertEqual(targets[0].label, "//donner/svg/text:text_backend_full")
        self.assertFalse(targets[0].compatible)
        self.assertEqual(targets[1].label, "//third_party/roboto:roboto")
        self.assertEqual(targets[1].kind, "embed_resources")


class PackagedResourceCmakeTest(unittest.TestCase):
    def test_parser_recovers_resource_identity_and_include_path(self):
        with tempfile.TemporaryDirectory() as td:
            workspace = Path(td)
            output = textwrap.dedent(f"""\
                # {workspace}/third_party/public-sans/BUILD.bazel:3:16
                packaged_resources_generate(
                  name = "public-sans_resource_gen",
                  resource_name = "public-sans",
                  header_output = "embed_resources/PublicSansFont.h",
                  ids = ["kPublicSansMediumOtf"],
                  srcs = ["//third_party/public-sans:PublicSans-Medium.otf"],
                  group = "essential",
                )
                """)
            targets = g._parse_cquery_build_output(output, workspace)
        self.assertEqual(len(targets), 1)
        self.assertEqual(targets[0].label, "//third_party/public-sans:public-sans")
        self.assertEqual(targets[0].kind, "packaged_resources")

    def test_emits_metadata_header_and_external_tree_without_payload_cpp(self):
        target = g.CMakeTarget("//third_party/public-sans:public-sans", "third_party/public-sans",
                               "public-sans", "packaged_resources", {"default"}, {})
        target.resource_attrs = dict(header_output="embed_resources/PublicSansFont.h",
                                     ids=["kPublicSansMediumOtf"],
                                     srcs=["//third_party/public-sans:PublicSans-Medium.otf"],
                                     group="essential")
        out = io.StringIO()
        g._emit_packaged_resources(out, target)
        generated = out.getvalue()
        self.assertIn("build_defs/packaged_resources.py", generated)
        self.assertIn("INTERFACE donner_base_packaged_resource", generated)
        self.assertIn("embed_resources/PublicSansFont.h", generated)
        self.assertIn("donner-assets", generated)
        self.assertNotIn(".otf.cpp", generated)
        self.assertNotIn("embed_resources.py", generated)
        self.assertNotIn("install(", generated)

    def test_rejects_mismatched_resource_lists(self):
        target = g.CMakeTarget("//fonts:fonts", "fonts", "fonts", "packaged_resources",
                               {"default"}, {})
        target.resource_attrs = dict(header_output="Font.h", ids=["kFont"], srcs=[], group="essential")
        with self.assertRaisesRegex(RuntimeError, "resource"):
            g._emit_packaged_resources(io.StringIO(), target)

    def test_rejects_source_or_header_traversal(self):
        for attrs in [
            dict(header_output="../escape.h", ids=["kFont"], srcs=["//fonts:font.ttf"], group="essential"),
            dict(header_output="Font.h", ids=["kFont"], srcs=["//fonts:../outside.ttf"], group="essential"),
        ]:
            target = g.CMakeTarget("//fonts:fonts", "fonts", "fonts", "packaged_resources",
                                   {"default"}, {})
            target.resource_attrs = attrs
            with self.subTest(attrs=attrs), self.assertRaisesRegex(RuntimeError, "resource"):
                g._emit_packaged_resources(io.StringIO(), target)

    def test_resource_metadata_wins_over_generated_header_wrapper(self):
        label = "//fonts:fonts"
        attrs = dict(header_output="Font.h", ids=["kFont"], srcs=["//fonts:font.ttf"],
                     group="essential")
        wrapper = g.ConfiguredTargetInfo(label, "fonts", "fonts", "cc_library", {}, True)
        resource = g.ConfiguredTargetInfo(label, "fonts", "fonts", "packaged_resources", attrs, True)
        targets = {}
        g._merge_configured_target(targets, wrapper, "default")
        g._merge_configured_target(targets, resource, "default")
        g._merge_configured_target(targets, wrapper, "text_full")
        g._merge_configured_target(targets, resource, "text_full")
        self.assertEqual(targets[label].kind, "packaged_resources")
        self.assertEqual(targets[label].configs, {"default", "text_full"})
        self.assertEqual(targets[label].resource_attrs, attrs)

    def test_rejects_inconsistent_resource_inputs_across_configurations(self):
        label = "//fonts:fonts"
        attrs = dict(header_output="Font.h", ids=["kFont"], srcs=["//fonts:font.ttf"],
                     group="essential")
        targets = {}
        g._merge_configured_target(targets, g.ConfiguredTargetInfo(
            label, "fonts", "fonts", "packaged_resources", attrs, True), "default")
        with self.assertRaisesRegex(RuntimeError, "metadata differs"):
            g._merge_configured_target(targets, g.ConfiguredTargetInfo(
                label, "fonts", "fonts", "packaged_resources",
                {**attrs, "srcs": ["//fonts:other.ttf"]}, True), "text_full")

    def test_emit_embed_resources_depends_on_embed_resources_and_xxd(self):
        info = g.EmbedInfo(
            package="donner/editor",
            name="notice",
            header_output="donner/editor/Notice.h",
            resources={"kEditorNoticeText": "notice_editor.txt"},
        )
        out = io.StringIO()
        g._emit_embed_resources(out, "donner/editor", info)
        generated = out.getvalue()
        self.assertIn("${PROJECT_SOURCE_DIR}/tools/embed_resources.py", generated)
        self.assertIn("${PROJECT_SOURCE_DIR}/tools/xxd.py", generated)


class CqueryExpressionTest(unittest.TestCase):
    def test_query_uses_positive_leaf_dependency_closure(self):
        self.assertEqual(g._CMAKE_LEAF_TARGET_PATTERNS, ("//:donner",))
        self.assertIn("deps((", g._CQUERY_TARGET_EXPRESSION)
        self.assertNotIn(" except ", g._CQUERY_TARGET_EXPRESSION)
        self.assertIn("//:donner", g._CQUERY_TARGET_EXPRESSION)
        self.assertNotIn("/...", g._CQUERY_TARGET_EXPRESSION)
        self.assertNotIn("//donner/svg/renderer/tests:all", g._CQUERY_TARGET_EXPRESSION)
        self.assertNotIn("//examples:render_test", g._CQUERY_TARGET_EXPRESSION)
        self.assertNotIn("//examples:svg_viewer", g._CQUERY_TARGET_EXPRESSION)
        self.assertNotIn("//donner/editor", g._CQUERY_TARGET_EXPRESSION)

    def test_skipped_packages_are_only_handwritten_cmake_packages(self):
        self.assertTrue(g._is_skipped_package("third_party/stb"))
        self.assertTrue(g._is_skipped_package("third_party/tiny-skia-cpp"))
        self.assertFalse(g._is_skipped_package("donner/editor"))
        self.assertFalse(g._is_skipped_package("donner/svg/renderer/geode"))


class GeneratedRootCmakeTest(unittest.TestCase):
    def test_cmake_consumer_example_is_not_part_of_generated_root(self):
        root_target = g.CMakeTarget(
            label="//:donner",
            package="",
            name="donner",
            kind="cc_library",
            configs=set(g._ALL_CONFIG_NAMES),
            values=g._target_value_map(),
        )

        with tempfile.TemporaryDirectory() as temp_dir:
            previous_cwd = Path.cwd()
            try:
                os.chdir(temp_dir)
                with mock.patch.object(g, "get_fetchcontent_externals", return_value=[]):
                    with mock.patch.object(
                        g,
                        "extract_versions_from_module_bazel",
                        return_value={"sheenbidi": "3.0.0"},
                    ):
                        with mock.patch.object(
                            g, "get_cmake_targets", return_value={"//:donner": root_target}
                        ):
                            g.generate_root()
                            g.generate_all_packages()
            finally:
                os.chdir(previous_cwd)

            contents = (Path(temp_dir) / "CMakeLists.txt").read_text()

        module = (_SCRIPT_DIR.parent.parent / "MODULE.bazel").read_text()
        brotli = re.search(
            r'archive_override\(\s*module_name\s*=\s*"brotli",(.*?)\n\)',
            module, re.DOTALL,
        )
        self.assertIsNotNone(brotli, "Brotli archive override must remain pinned")
        integrity = re.search(r'integrity = "sha256-([^"]+)"', brotli.group(1))
        url = re.search(r'urls = \["([^"]+)"\]', brotli.group(1))
        self.assertIsNotNone(integrity, "Brotli archive requires a SHA256 digest")
        self.assertIsNotNone(url, "Brotli archive requires one release URL")
        self.assertIn(f"  URL {url.group(1)}", contents)
        self.assertIn(f"  URL_HASH SHA256={base64.b64decode(integrity.group(1)).hex()}", contents)
        release = re.search(r"/v([^/]+)\.tar\.gz$", url.group(1))
        self.assertIsNotNone(release, "Brotli source must be a release archive")
        for directory, suffix in (("SOURCE_DIR", "src"), ("BINARY_DIR", "build")):
            self.assertIn(
                f'  {directory} "${{FETCHCONTENT_BASE_DIR}}/brotli-{release.group(1)}-{suffix}"',
                contents,
            )

        bidi = contents.split("if(DONNER_TEXT)\n", 1)[1].split("endif() # DONNER_TEXT", 1)[0]
        self.assertIn("function(donner_fetch_sheenbidi)", bidi)
        self.assertIn("endfunction()\ndonner_fetch_sheenbidi()", bidi)
        self.assertIn(
            "URL https://github.com/Tehreer/SheenBidi/archive/refs/tags/v3.0.0.tar.gz", bidi)
        self.assertIn(
            "URL_HASH SHA256=86c56014034739ba39a24c23eb00323b0bf6f737354f665786015fca842af786",
            bidi,
        )
        self.assertIn("FetchContent_MakeAvailable(sheenbidi)", bidi)
        for option, value in (("BUILD_TESTING", "OFF"), ("BUILD_GENERATOR", "OFF"),
                              ("SB_CONFIG_EXPERIMENTAL_TEXT_API", "OFF"),
                              ("SB_CONFIG_UNITY", "ON")):
            self.assertIn(f"set({option} {value})", bidi)
            self.assertNotIn(f"set({option} {value} CACHE", bidi)

        self.assertNotIn("DONNER_BUILD_EXAMPLES", contents)
        # Issue #1212: the generated root must not advertise a test contract
        # that the lib-closure discovery cannot fulfill.
        self.assertNotIn("DONNER_BUILD_TESTS", contents)
        self.assertNotIn("enable_testing()", contents)
        self.assertIn("add_library(donner INTERFACE)", contents)
        for revision in re.findall(r"GIT_TAG\s+(\S+)", contents):
            self.assertRegex(revision, r"^[0-9a-f]{40}$")
        self.assertNotIn("examples/cmake_consumer", contents)
        self.assertIn("PATCH_COMMAND ${CMAKE_COMMAND}", contents)
        self.assertIn("-DSOURCE_DIR=<SOURCE_DIR>", contents)
        self.assertIn("third_party/woff2_bounded_decode.patch", contents)
        self.assertIn("tools/cmake/apply_woff2_patch.cmake", contents)


class GeneratedCompileBudgetTest(unittest.TestCase):
    def test_clang_budget_is_scoped_to_clang_for_all_target_kinds(self):
        # cc_test targets are skipped by the generator (issue #1212), so they
        # are not part of the emission matrix.
        for kind, concrete in [("cc_library", True), ("cc_library", False),
                               ("cc_binary", True)]:
            with self.subTest(kind=kind, concrete=concrete):
                contents = self._generate(kind, concrete)
                self.assertIn(
                    "$<$<CXX_COMPILER_ID:Clang,AppleClang>:-fconstexpr-steps=2097152>",
                    contents,
                )
                self.assertNotRegex(contents, r"(?m)^target_compile_options\([^\n]* -fconstexpr-steps=")
                self.assertIn("-Wall", contents)

    @staticmethod
    def _generate(kind, concrete):
        values = g._target_value_map()
        values["hdrs"]["Shader.h"] = set(g._ALL_CONFIG_NAMES)
        if concrete:
            values["srcs"]["Shader.cc"] = set(g._ALL_CONFIG_NAMES)
        values["copts"]["-fconstexpr-steps=2097152"] = set(g._ALL_CONFIG_NAMES)
        values["copts"]["-Wall"] = set(g._ALL_CONFIG_NAMES)
        target = g.CMakeTarget(
            label="//donner/gpu/shader:budget_probe", package="donner/gpu/shader",
            name="budget_probe", kind=kind, configs=set(g._ALL_CONFIG_NAMES), values=values,
        )
        with tempfile.TemporaryDirectory() as temp_dir:
            previous_cwd = Path.cwd()
            try:
                os.chdir(temp_dir)
                with mock.patch.object(g, "get_cmake_targets", return_value={target.label: target}):
                    g.generate_all_packages()
                return Path("donner/gpu/shader/CMakeLists.txt").read_text()
            finally:
                os.chdir(previous_cwd)


class BidiRuntimeFeatureBoundaryTest(unittest.TestCase):
    @staticmethod
    def _targets():
        targets = {}
        package = "donner/svg/text"
        for config in g.CMAKE_CONFIGS:
            attrs_by_name = {
                "bidi_control": {"hdrs": [f"//{package}:BidiControl.h"]},
                "bidi_types": {
                    "hdrs": [f"//{package}:BidiParagraph.h"],
                    "deps": [f"//{package}:bidi_control"],
                },
            }
            for name, source in (("text_engine", "TextEngine.cc"),
                                 ("text_backend_simple", "TextBackendSimple.cc")):
                attrs = {"srcs": [f"//{package}:{source}"],
                         "deps": [f"//{package}:bidi_types"], "implementation_deps": [],
                         "local_defines": []}
                if config.text:
                    attrs["implementation_deps"].append(f"//{package}:bidi_paragraph")
                    attrs["local_defines"].append("DONNER_TEXT_ENABLED")
                if name == "text_engine" and config.text_full:
                    attrs["local_defines"].append("DONNER_TEXT_FULL")
                attrs_by_name[name] = attrs
            if config.text:
                attrs_by_name["bidi_paragraph"] = {
                    "srcs": [f"//{package}:BidiParagraph.cc"],
                    "deps": [f"//{package}:bidi_types"],
                    "implementation_deps": ["@sheenbidi//:sheenbidi"],
                }
            for name, attrs in attrs_by_name.items():
                info = g.ConfiguredTargetInfo(
                    label=f"//{package}:{name}", package=package, name=name,
                    kind="cc_library", attrs=attrs, compatible=True,
                )
                g._merge_configured_target(targets, info, config.name)
        return targets

    def _emit(self, name):
        targets = self._targets()
        target = targets[f"//donner/svg/text:{name}"]
        output = io.StringIO()
        g._emit_package_target(output, target.package, target, g._targets_by_cmake_name(targets))
        return output.getvalue()

    def test_types_remain_header_only_without_a_runtime_dependency(self):
        text = self._emit("bidi_types")
        self.assertIn("add_library(donner_svg_text_bidi_types INTERFACE)", text)
        self.assertIn("BidiParagraph.h", text)
        self.assertIn(
            "target_link_libraries(donner_svg_text_bidi_types INTERFACE "
            "donner_svg_text_bidi_control)", text,
        )
        self.assertNotIn("if(DONNER_TEXT", text)
        self.assertNotIn("SheenBidi", text)
        self.assertNotIn("donner_svg_text_bidi_paragraph", text)

    def test_runtime_target_and_external_link_are_guarded_by_text(self):
        text = self._emit("bidi_paragraph")
        self.assertTrue(text.startswith("if(DONNER_TEXT)\nadd_library("))
        self.assertIn("BidiParagraph.cc", text)
        self.assertIn("SheenBidi", text)
        self.assertTrue(text.endswith("endif() # DONNER_TEXT\n"))

    def test_always_present_text_callers_guard_the_runtime_and_compile_definition(self):
        for name in ("text_engine", "text_backend_simple"):
            with self.subTest(name=name):
                text = self._emit(name)
                cmake_name = f"donner_svg_text_{name}"
                self.assertTrue(text.startswith(f"add_library({cmake_name}\n"))
                self.assertIn(
                    f"target_link_libraries({cmake_name} PUBLIC donner_svg_text_bidi_types)", text,
                )
                self.assertIn(
                    "if(DONNER_TEXT)\n"
                    f"  target_compile_definitions({cmake_name} PRIVATE DONNER_TEXT_ENABLED)\n"
                    "endif()", text,
                )
                self.assertNotRegex(text, r"target_compile_definitions\([^\n]* PUBLIC DONNER_TEXT")
                self.assertIn(
                    "if(DONNER_TEXT)\n"
                    f"  target_link_libraries({cmake_name} PUBLIC donner_svg_text_bidi_paragraph)\n"
                    "endif()", text,
                )
                if name == "text_engine":
                    self.assertIn(
                        "if(DONNER_TEXT_FULL)\n"
                        f"  target_compile_definitions({cmake_name} PRIVATE DONNER_TEXT_FULL)\n"
                        "endif()", text,
                    )


class NativeSpeedOptionsTest(unittest.TestCase):
    def test_configured_speed_option_is_private_and_preserves_caller_options(self):
        values = g._target_value_map()
        target = g.CMakeTarget(
            label="//donner/svg/renderer:speed_probe", package="donner/svg/renderer",
            name="speed_probe", kind="cc_library", configs=set(g._ALL_CONFIG_NAMES), values=values,
        )
        info = g.ConfiguredTargetInfo(
            label=target.label, package=target.package, name=target.name, kind=target.kind,
            attrs={"srcs": ["//donner/svg/renderer:Speed.cc"],
                   "copts": ["-DKEEP_CALLER_OPTION=1", "-O3", "-O2"],
                   "native_optimization_level": "O2"}, compatible=True,
        )
        for config in g.CMAKE_CONFIGS:
            g._record_cpp_attrs(target, info, config.name)
        emission = g._prepare_emission(target, target.package)
        output = io.StringIO()
        g._emit_library_target(output, emission)
        text = output.getvalue()
        self.assertIn("PRIVATE", text)
        self.assertRegex(text, r"target_compile_options\([^\n]* PRIVATE [^\n]*-O2")
        self.assertIn("-DKEEP_CALLER_OPTION=1", text)
        self.assertNotIn("-O3", text)
        self.assertNotRegex(text, r"target_compile_options\([^\n]* (PUBLIC|INTERFACE) [^\n]*-O2")

    def test_selected_o3_replaces_conflicting_cmake_optimization(self):
        values = g._target_value_map()
        values["srcs"]["Kernel.cc"] = set(g._ALL_CONFIG_NAMES)
        values["copts"]["-O2"] = set(g._ALL_CONFIG_NAMES)
        values["copts"]["-O3"] = set(g._ALL_CONFIG_NAMES)
        values["native_optimization_level"]["O3"] = set(g._ALL_CONFIG_NAMES)
        target = g.CMakeTarget(
            label="//donner/svg/renderer:kernel", package="donner/svg/renderer", name="kernel",
            kind="cc_library", configs=set(g._ALL_CONFIG_NAMES), values=values,
        )
        emission = g._prepare_emission(target, target.package)
        self.assertEqual(emission.copts, ["-O3"])
        self.assertEqual(emission.option_scope, "PRIVATE")

    def test_header_only_target_does_not_export_speed_flags(self):
        values = g._target_value_map()
        values["hdrs"]["Header.h"] = set(g._ALL_CONFIG_NAMES)
        values["copts"]["-O2"] = set(g._ALL_CONFIG_NAMES)
        values["native_optimization_level"]["O2"] = set(g._ALL_CONFIG_NAMES)
        target = g.CMakeTarget(
            label="//donner/base:header", package="donner/base", name="header",
            kind="cc_library", configs=set(g._ALL_CONFIG_NAMES), values=values,
        )
        emission = g._prepare_emission(target, target.package)
        self.assertEqual(emission.copts, [])

    def test_png_encoder_optimized_except_debug(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            previous_cwd = Path.cwd()
            try:
                os.chdir(temp_dir)
                target = g.CMakeTarget(
                    label="//:donner", package="", name="donner", kind="cc_library",
                    configs=set(g._ALL_CONFIG_NAMES), values=g._target_value_map(),
                )
                with (
                    mock.patch.object(g, "get_fetchcontent_externals", return_value=[]),
                    mock.patch.object(g, "extract_versions_from_module_bazel",
                                      return_value={"sheenbidi": "3.0.0"}),
                    mock.patch.object(g, "get_cmake_targets", return_value={"//:donner": target}),
                ):
                    g.generate_root()
                text = Path("CMakeLists.txt").read_text()
            finally:
                os.chdir(previous_cwd)
        self.assertIn(
            "target_compile_options(stb_image_write PRIVATE $<$<NOT:$<CONFIG:Debug>>:-O2>)",
            text,
        )


class SkippedTestTargetsTest(unittest.TestCase):
    def test_cc_test_targets_are_not_emitted(self):
        values = g._target_value_map()
        values["srcs"]["Svg_tests.cc"] = set(g._ALL_CONFIG_NAMES)
        values["hdrs"]["Svg_tests.h"] = set(g._ALL_CONFIG_NAMES)
        target = g.CMakeTarget(
            label="//donner/svg/tests:svg_tests", package="donner/svg/tests",
            name="svg_tests", kind="cc_test", configs=set(g._ALL_CONFIG_NAMES),
            values=values,
        )
        with tempfile.TemporaryDirectory() as temp_dir:
            previous_cwd = Path.cwd()
            try:
                os.chdir(temp_dir)
                with mock.patch.object(g, "get_cmake_targets", return_value={target.label: target}):
                    g.generate_all_packages()
                contents = Path("donner/svg/tests/CMakeLists.txt").read_text()
            finally:
                os.chdir(previous_cwd)

        self.assertNotIn("svg_tests", contents)
        self.assertNotIn("add_executable", contents)
        self.assertNotIn("add_test", contents)


class ConditionDerivationTest(unittest.TestCase):
    def _configs_where(self, predicate):
        return {config.name for config in g.CMAKE_CONFIGS if predicate(config)}

    def test_common_feature_conditions_are_simplified(self):
        self.assertIsNone(g._condition_for_config_names(g._ALL_CONFIG_NAMES))
        self.assertEqual(
            g._condition_for_config_names(self._configs_where(lambda c: c.text)),
            "DONNER_TEXT",
        )
        self.assertEqual(
            g._condition_for_config_names(self._configs_where(lambda c: c.text_full)),
            "DONNER_TEXT_FULL",
        )
        self.assertEqual(
            g._condition_for_config_names(self._configs_where(lambda c: c.filters)),
            "DONNER_FILTERS",
        )

    def test_threading_off_is_sampled_and_guarded(self):
        threaded = self._configs_where(lambda c: c.threading)
        compiled_out = self._configs_where(lambda c: not c.threading)
        self.assertEqual(len(threaded), len(compiled_out))
        for config in g.CMAKE_CONFIGS:
            self.assertEqual("--//donner/base:threading=false" in config.bazel_args,
                             not config.threading, config.name)
        self.assertEqual(g._condition_for_config_names(threaded), "DONNER_THREADING")
        self.assertEqual(g._condition_for_config_names(compiled_out), "NOT DONNER_THREADING")

    def test_thread_library_links_only_with_threading(self):
        out = io.StringIO()
        g._emit_threading_link(out, g._THREADING_CONFIG_TARGET, "INTERFACE")
        self.assertEqual(out.getvalue(), "if(DONNER_THREADING)\n"
                         "  target_link_libraries(donner_base_threading_config INTERFACE "
                         "Threads::Threads)\nendif()\n")
        other = io.StringIO()
        g._emit_threading_link(other, "donner_base_tasks_task_scheduler", "PUBLIC")
        self.assertEqual(other.getvalue(), "")

    def test_values_for_target_uses_feature_conditions(self):
        target = g.CMakeTarget(
            label="//donner/svg/renderer:renderer_tiny_skia",
            package="donner/svg/renderer",
            name="renderer_tiny_skia",
            kind="cc_library",
            configs=set(g._ALL_CONFIG_NAMES),
            values={
                "defines": {
                    "DONNER_TEXT_ENABLED": self._configs_where(lambda c: c.text),
                    "DONNER_FILTERS_ENABLED": self._configs_where(lambda c: c.filters),
                },
            },
        )

        fixed, conditional = g._values_for_target(target, "defines")

        self.assertEqual(fixed, [])
        self.assertEqual(
            dict(conditional),
            {"DONNER_TEXT_ENABLED": "DONNER_TEXT", "DONNER_FILTERS_ENABLED": "DONNER_FILTERS"},
        )

    def test_woff2_condition_uses_cmake_specific_option(self):
        target = g.CMakeTarget(
            label="//donner/svg/resources:font_manager",
            package="donner/svg/resources",
            name="font_manager",
            kind="cc_library",
            configs=set(g._ALL_CONFIG_NAMES),
            values={"defines": {}},
        )

        condition = g._condition_for_item(
            target,
            "DONNER_TEXT_WOFF2_ENABLED",
            self._configs_where(lambda c: c.text_full),
        )

        self.assertEqual(condition, "DONNER_TEXT_WOFF2")

    def test_dependency_condition_respects_referenced_target_guard(self):
        all_configs_target = g.CMakeTarget(
            label="//donner/svg/renderer/tests:text_backend_tests",
            package="donner/svg/renderer/tests",
            name="text_backend_tests",
            kind="cc_test",
            configs=set(g._ALL_CONFIG_NAMES),
            values={"deps": {}},
        )
        text_full_dep = g.CMakeTarget(
            label="//donner/svg/text:text_backend_full",
            package="donner/svg/text",
            name="text_backend_full",
            kind="cc_library",
            configs=self._configs_where(lambda c: c.text_full),
            values={"deps": {}},
        )

        condition = g._condition_for_dep(
            all_configs_target,
            "donner_svg_text_text_backend_full",
            set(g._ALL_CONFIG_NAMES),
            {"donner_svg_text_text_backend_full": text_full_dep},
        )

        self.assertEqual(condition, "DONNER_TEXT_FULL")

    def test_target_configs_constrained_by_unavailable_direct_dep(self):
        text_full_configs = self._configs_where(lambda c: c.text_full)
        all_config_values = g._target_value_map()
        all_config_values["srcs"]["TextBackend_tests.cc"] = set(g._ALL_CONFIG_NAMES)
        all_config_values["deps"]["//donner/svg/text:text_backend_full"] = set(g._ALL_CONFIG_NAMES)
        text_full_values = g._target_value_map()
        text_full_values["srcs"]["TextBackendFull.cc"] = set(text_full_configs)
        targets = {
            "//donner/svg/renderer/tests:text_backend_tests": g.CMakeTarget(
                label="//donner/svg/renderer/tests:text_backend_tests",
                package="donner/svg/renderer/tests",
                name="text_backend_tests",
                kind="cc_test",
                configs=set(g._ALL_CONFIG_NAMES),
                values=all_config_values,
            ),
            "//donner/svg/text:text_backend_full": g.CMakeTarget(
                label="//donner/svg/text:text_backend_full",
                package="donner/svg/text",
                name="text_backend_full",
                kind="cc_library",
                configs=set(text_full_configs),
                values=text_full_values,
            ),
        }

        g._constrain_target_configs_by_dependency_compatibility(targets)

        constrained = targets["//donner/svg/renderer/tests:text_backend_tests"]
        self.assertEqual(constrained.configs, text_full_configs)
        self.assertEqual(constrained.values["srcs"]["TextBackend_tests.cc"], text_full_configs)
        self.assertEqual(
            constrained.values["deps"]["//donner/svg/text:text_backend_full"],
            text_full_configs,
        )


class ExtractTargetsAndRefsTest(unittest.TestCase):
    """Smoke test the CMake parser on synthetic input."""

    def test_parse_add_library(self):
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "CMakeLists.txt").write_text(
                "add_library(foo foo.cc foo.h)\n"
                "target_link_libraries(foo PUBLIC bar baz)\n"
                "add_library(bar bar.cc)\n"
                "target_sources(bar PRIVATE bar_extra.cc)\n"
            )
            defined, linked, sources = g._extract_cmake_targets_and_refs(root)
            self.assertIn("foo", defined)
            self.assertIn("bar", defined)
            # foo links to bar and baz
            foo_links = {t for t, _ in linked.get("foo", [])}
            self.assertEqual(foo_links, {"bar", "baz"})
            # bar sources include bar.cc and bar_extra.cc
            bar_srcs = {s for s, _ in sources.get("bar", [])}
            self.assertEqual(bar_srcs, {"bar.cc", "bar_extra.cc"})

    def test_parse_add_executable(self):
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "CMakeLists.txt").write_text(
                "add_executable(my_test my_test.cc)\n"
            )
            defined, _, sources = g._extract_cmake_targets_and_refs(root)
            self.assertIn("my_test", defined)
            self.assertIn("my_test.cc", {s for s, _ in sources.get("my_test", [])})

    def test_comments_stripped(self):
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "CMakeLists.txt").write_text(
                "# add_library(fake fake.cc)\n"
                "add_library(real real.cc)\n"
            )
            defined, _, _ = g._extract_cmake_targets_and_refs(root)
            self.assertIn("real", defined)
            self.assertNotIn("fake", defined)


class CmakeBuildParallelEnvironmentTest(unittest.TestCase):
    def test_standard_environment_controls_default_jobs(self):
        with mock.patch.dict(os.environ, {"CMAKE_BUILD_PARALLEL_LEVEL": "2"}):
            self.assertEqual(g._cmake_build_parallel_jobs(None), 2)
            self.assertEqual(g._cmake_build_parallel_jobs(1), 1)

    def test_unset_environment_preserves_host_default(self):
        with mock.patch.dict(os.environ, {}, clear=True), mock.patch.object(g.os, "cpu_count", return_value=8):
            self.assertEqual(g._cmake_build_parallel_jobs(None), 8)

    def test_invalid_environment_fails_before_configuring(self):
        for value in ("0", "-1", "invalid"):
            with self.subTest(value=value), mock.patch.dict(
                os.environ, {"CMAKE_BUILD_PARALLEL_LEVEL": value}
            ), mock.patch.object(g.subprocess, "run") as command:
                error = g._run_cmake_build_validation(Path("source"), Path("build"))
                self.assertIn("Invalid CMake build concurrency", error)
                command.assert_not_called()

    def test_empty_environment_uses_native_tool_default(self):
        completed = mock.Mock(returncode=0, stdout="")
        with mock.patch.dict(os.environ, {"CMAKE_BUILD_PARALLEL_LEVEL": ""}), mock.patch.object(
            g.subprocess, "run", return_value=completed
        ) as command:
            self.assertIsNone(g._run_cmake_build_validation(Path("source"), Path("build")))
        self.assertEqual(command.call_args_list[1].args[0],
                         ["cmake", "--build", "build", "--parallel"])
        with mock.patch.dict(os.environ, {"CMAKE_BUILD_PARALLEL_LEVEL": ""}):
            self.assertIsNone(g._cmake_build_parallel_jobs(None))
            self.assertEqual(g._cmake_build_parallel_jobs(1), 1)

    def test_environment_is_forwarded_to_the_build_command(self):
        completed = mock.Mock(returncode=0, stdout="")
        with mock.patch.dict(os.environ, {"CMAKE_BUILD_PARALLEL_LEVEL": "2"}), mock.patch.object(
            g.subprocess, "run", return_value=completed
        ) as command:
            self.assertIsNone(g._run_cmake_build_validation(Path("source"), Path("build")))
        self.assertEqual(command.call_args_list[1].args[0],
                         ["cmake", "--build", "build", "--parallel", "2"])


class CheckedGenerationTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(tmp.name)
        self.workspace = Path.cwd()
        self.root = Path("CMakeLists.txt")
        self.root.write_text("original root")
        Path("lib").mkdir()
        self.package = Path("lib/CMakeLists.txt")
        Path("consumer").mkdir()
        self.handwritten = Path("consumer/CMakeLists.txt")
        self.handwritten.write_text("handwritten consumer")
        self.checked_root = "add_subdirectory(lib)\n"
        self.checked_package = "add_library(sample INTERFACE)\n"

    def run_check(self, *args, package_text=None, build_error=None, expected=0, during_build=None):
        def root(staged):
            (staged / self.root).write_text(self.checked_root)

        def package(staged):
            (staged / "lib").mkdir()
            text = self.checked_package if package_text is None else package_text
            (staged / self.package).write_text(text)

        def build(workspace, _build_dir):
            self.assertEqual(workspace, self.workspace)
            self.assertEqual(self.root.read_text(), self.checked_root)
            self.assertEqual(self.package.read_text(), self.checked_package)
            if during_build:
                during_build()
            return build_error

        with mock.patch.object(sys, "argv", ["gen_cmakelists.py", "--check", *args]), \
                mock.patch.object(g, "generate_root", side_effect=root) as gen_root, \
                mock.patch.object(g, "generate_all_packages", side_effect=package) as gen_packages, \
                mock.patch.object(g, "_run_cmake_build_validation", side_effect=build), \
                mock.patch.object(g, "_unmapped_deps", []), self.assertRaises(SystemExit) as exit_:
            g.main()
        self.assertEqual(exit_.exception.code, expected)
        gen_root.assert_called_once()
        gen_packages.assert_called_once()
        self.assertEqual(self.handwritten.read_text(), "handwritten consumer")

    def test_plain_check_then_keep_the_exact_checked_files(self):
        self.run_check()
        self.assertEqual(self.root.read_text(), "original root")
        self.assertFalse(self.package.exists())
        self.run_check("--keep-generated")
        self.assertEqual(self.root.read_text(), self.checked_root)
        self.assertEqual(self.package.read_text(), self.checked_package)

    def test_validation_failure_leaves_originals_in_place(self):
        self.run_check("--keep-generated", package_text="add_library(sample missing.cc)\n", expected=1)
        self.assertEqual(self.root.read_text(), "original root")
        self.assertFalse(self.package.exists())

    def test_failed_deep_check_restores_originals_and_removes_new_files(self):
        self.run_check("--build", "--keep-generated", build_error="failed build", expected=1)
        self.assertEqual(self.root.read_text(), "original root")
        self.assertFalse(self.package.exists())

    def test_partial_install_restores_the_preceding_file(self):
        self.package.mkdir()
        with self.assertRaisesRegex(ValueError, "destination is not a file"):
            self.run_check("--keep-generated")
        self.assertEqual(self.root.read_text(), "original root")
        self.assertTrue(self.package.is_dir())

    def test_deep_check_rollback_precedes_another_writers_install(self):
        script = textwrap.dedent("""
            from pathlib import Path
            import sys
            sys.path.insert(0, sys.argv.pop(1))
            import gen_cmakelists as g
            def root(out=Path(".")):
                (out / "CMakeLists.txt").write_text("add_subdirectory(lib)\\n# later writer")
            def packages(out=Path(".")):
                (out / "lib").mkdir(exist_ok=True)
                (out / "lib/CMakeLists.txt").write_text("add_library(later INTERFACE)")
            g.generate_root = root
            g.generate_all_packages = packages
            print("ready", flush=True)
            g.main()
        """)
        for args in ([], ["--check", "--keep-generated"]):
            with self.subTest(writer=args):
                writers = []

                def start_writer():
                    writer = subprocess.Popen([sys.executable, "-c", script, str(_SCRIPT_DIR), *args],
                                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                    writers.append(writer)
                    self.assertEqual(writer.stdout.readline().strip(), "ready")
                    with self.assertRaises(subprocess.TimeoutExpired):
                        writer.wait(timeout=0.3)
                    self.assertEqual(self.root.read_text(), self.checked_root)

                try:
                    self.run_check("--build", during_build=start_writer)
                    output, _ = writers[0].communicate(timeout=15)
                    self.assertEqual(writers[0].returncode, 0, output)
                    self.assertIn("later writer", self.root.read_text())
                    self.assertEqual(self.package.read_text(), "add_library(later INTERFACE)")
                finally:
                    for writer in writers:
                        if writer.poll() is None:
                            writer.kill()
                        writer.communicate()

    def test_plain_deep_check_restores_an_existing_symlink(self):
        self.package.symlink_to("../consumer/CMakeLists.txt")
        self.run_check("--build")
        self.assertTrue(self.package.is_symlink())
        self.assertEqual(os.readlink(self.package), "../consumer/CMakeLists.txt")
        self.assertEqual(self.root.read_text(), "original root")


class CmakeBuildValidationTest(unittest.TestCase):
    def _completed_cmake_process(self, returncode=0, stdout=""):
        return g.subprocess.CompletedProcess(
            args=[],
            returncode=returncode,
            stdout=stdout,
        )

    def test_reports_missing_cmake_command(self):
        with tempfile.TemporaryDirectory() as source_dir_str:
            source_dir = Path(source_dir_str)
            build_dir = source_dir / "build"

            with mock.patch.object(g.subprocess, "run", side_effect=FileNotFoundError):
                error = g._run_cmake_build_validation(source_dir, build_dir, jobs=1)

            self.assertIsNotNone(error)
            self.assertIn("cmake command not found", error)

    def test_build_succeeds_for_valid_tree(self):
        with tempfile.TemporaryDirectory() as source_dir_str:
            source_dir = Path(source_dir_str)
            build_dir = source_dir / "build"
            (source_dir / "CMakeLists.txt").write_text(
                textwrap.dedent(
                    """\
                    cmake_minimum_required(VERSION 3.20)
                    project(cmake_build_validation_ok LANGUAGES C)
                    add_library(smoke STATIC smoke.c)
                    """
                )
            )
            (source_dir / "smoke.c").write_text("int Smoke(void) { return 42; }\n")

            with mock.patch.object(
                g.subprocess,
                "run",
                side_effect=[
                    self._completed_cmake_process(),
                    self._completed_cmake_process(),
                ],
            ) as run:
                error = g._run_cmake_build_validation(source_dir, build_dir, jobs=1)

            self.assertIsNone(error)
            self.assertEqual(
                run.call_args_list,
                [
                    mock.call(
                        ["cmake", "-S", ".", "-B", str(build_dir)],
                        cwd=source_dir,
                        text=True,
                        stdout=g.subprocess.PIPE,
                        stderr=g.subprocess.STDOUT,
                        check=False,
                    ),
                    mock.call(
                        ["cmake", "--build", str(build_dir), "--parallel", "1"],
                        cwd=source_dir,
                        text=True,
                        stdout=g.subprocess.PIPE,
                        stderr=g.subprocess.STDOUT,
                        check=False,
                    ),
                ],
            )

    def test_build_reports_compile_failure(self):
        with tempfile.TemporaryDirectory() as source_dir_str:
            source_dir = Path(source_dir_str)
            build_dir = source_dir / "build"
            (source_dir / "CMakeLists.txt").write_text(
                textwrap.dedent(
                    """\
                    cmake_minimum_required(VERSION 3.20)
                    project(cmake_build_validation_fail LANGUAGES C)
                    add_library(smoke STATIC smoke.c)
                    """
                )
            )
            (source_dir / "smoke.c").write_text(
                '#include "missing_header_for_build_validation.h"\n'
                "int Smoke(void) { return 42; }\n"
            )

            with mock.patch.object(
                g.subprocess,
                "run",
                side_effect=[
                    self._completed_cmake_process(),
                    self._completed_cmake_process(
                        returncode=2,
                        stdout=(
                            "smoke.c:1:10: fatal error: "
                            "'missing_header_for_build_validation.h' file not found\n"
                        ),
                    ),
                ],
            ):
                error = g._run_cmake_build_validation(source_dir, build_dir, jobs=1)

            self.assertIsNotNone(error)
            self.assertIn("CMake build failed:", error)
            self.assertIn("missing_header_for_build_validation.h", error)


class RustToolchainInEmittedCMakeTest(unittest.TestCase):
    """Emitted CMakeLists.txt files are git-ignored, so --check reads them."""

    def _validate(self, contents):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "CMakeLists.txt").write_text(contents, encoding="utf-8")
            return g._rust_toolchain_errors(root, {Path("CMakeLists.txt")})

    def test_a_cargo_command_is_an_error(self):
        errors = self._validate(
            'add_custom_command(OUTPUT x COMMAND cargo build --release)\n'
        )
        self.assertEqual(len(errors), 1, errors)
        self.assertIn("invokes a Rust toolchain", errors[0])
        self.assertIn("cargo", errors[0])

    def test_corrosion_import_is_an_error_whatever_the_case(self):
        errors = self._validate("Corrosion_Import_Crate(MANIFEST_PATH Cargo.toml)\n")
        self.assertEqual(len(errors), 1, errors)
        self.assertIn("corrosion", errors[0])

    def test_ordinary_cmake_is_not_an_error(self):
        self.assertEqual(self._validate("add_library(donner_base STATIC a.cc)\n"), [])

    def test_the_error_reaches_validate_generated_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "CMakeLists.txt").write_text("COMMAND rustc x.rs\n", encoding="utf-8")
            errors = g._validate_generated_output(root, root, {Path("CMakeLists.txt")})
        self.assertTrue(
            any("invokes a Rust toolchain" in e for e in errors),
            errors,
        )


class InstallSurfaceInEmittedCMakeTest(unittest.TestCase):
    def test_install_rule_is_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "CMakeLists.txt").write_text(
                "install(TARGETS donner DESTINATION lib)\n",
                encoding="utf-8",
            )
            errors = g._validate_generated_output(root, root, {Path("CMakeLists.txt")})
        self.assertTrue(
            any("before install artifacts are scanned" in error for error in errors),
            errors,
        )

    def test_ordinary_generated_tree_has_no_install_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "CMakeLists.txt").write_text(
                "add_library(donner INTERFACE)\n",
                encoding="utf-8",
            )
            errors = g._install_surface_errors(root, {Path("CMakeLists.txt")})
        self.assertEqual(errors, [])


class AlwayslinkEmissionTest(unittest.TestCase):
    def test_alwayslink_library_emits_object_and_interface_target_objects(self):
        target = g.CMakeTarget(
            label="//pkg:reg",
            package="pkg",
            name="reg",
            kind="cc_library",
            configs={"default"},
            values=g._target_value_map(),
        )
        info = g.ConfiguredTargetInfo(
            label="//pkg:reg",
            package="pkg",
            name="reg",
            kind="cc_library",
            attrs={
                "srcs": ["//pkg:reg.cc"],
                "hdrs": ["//pkg:reg.h"],
                "alwayslink": True,
            },
            compatible=True,
        )
        g._record_cpp_attrs(target, info, "default")
        buf = io.StringIO()
        g._emit_package_target(buf, "pkg", target, {"donner_pkg_reg": target})
        emitted = buf.getvalue()
        self.assertIn("add_library(donner_pkg_reg OBJECT\n", emitted)
        self.assertIn(
            "target_sources(donner_pkg_reg INTERFACE $<TARGET_OBJECTS:donner_pkg_reg>)\n",
            emitted,
        )

    def test_non_alwayslink_library_is_not_object(self):
        buf = io.StringIO()
        g.write_library(buf, "pkg_normal", ["a.cc"], ["a.h"], alwayslink=False)
        emitted = buf.getvalue()
        self.assertIn("add_library(pkg_normal\n", emitted)
        self.assertNotIn("OBJECT", emitted)
        self.assertNotIn("TARGET_OBJECTS", emitted)


if __name__ == "__main__":
    unittest.main()
