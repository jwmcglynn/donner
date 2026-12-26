"""Checks sanitizer variant flags and package declarations.

build_defs/sanitizer_variants.bzl lists, for each sanitizer variant, the compile options, link
options and features its transition adds. They must be the ones `--config=asan` and `--config=tsan`
apply, so a variant run in the native CI invocation and a local `--config` run build the same code.
"""

import ast
import os
import re
import shlex
import types
import unittest
from pathlib import Path

_RC_LINE = re.compile(r"^build:(asan|tsan)\s+(.*?)\s*$")
_ALL_RC_LINE = re.compile(r"^([a-z_-]+):([A-Za-z0-9_.+-]+)\s+(.*?)\s*$")
_TEST_SECTIONS = ("always", "common", "build", "test")
_LEAK_CHECKING_ASAN_CONFIGS = (
    "asan",
    "asan-fuzzer",
    "asan-lane",
    "asan-geode-pr",
    "fuzz-lane",
    "fuzz-lane-text-full",
    "fuzz-lane-geode",
    "fuzz-lane-production-soak",
)


def _runfile(path):
    return Path(os.environ["TEST_SRCDIR"]) / os.environ["TEST_WORKSPACE"] / path


def _config_flags(rc_text):
    """{config: [flags]} for the `build:asan` and `build:tsan` lines, in file order."""
    flags = {}
    for line in rc_text.splitlines():
        match = _RC_LINE.match(line)
        if match:
            flags.setdefault(match.group(1), []).extend(shlex.split(match.group(2), comments=True))
    return flags


def _values(flags, option):
    prefix = "--%s=" % option
    return [flag[len(prefix):] for flag in flags if flag.startswith(prefix)]


def _parse_rc_configs(rc_text):
    """{(section, config): [flags]} for every `<section>:<config>` line, in file order."""
    configs = {}
    for line in rc_text.splitlines():
        match = _ALL_RC_LINE.match(line)
        if match:
            key = (match.group(1), match.group(2))
            configs.setdefault(key, []).extend(shlex.split(match.group(3), comments=True))
    return configs


def _expand_section_flags(section, name, configs):
    flags = []
    for flag in configs.get((section, name), ()):
        if flag.startswith("--config="):
            flags.extend(_expand_test_flags(flag.split("=", 1)[1], configs))
        else:
            flags.append(flag)
    return flags


def _expand_test_flags(name, configs):
    """Flags `--config=<name>` applies to `bazel test`, in Bazel's section order."""
    flags = []
    for section in _TEST_SECTIONS:
        flags.extend(_expand_section_flags(section, name, configs))
    return flags


def _last_test_runner_strategy(flags):
    strategies = [
        value.split("=", 1)[1]
        for value in _values(flags, "strategy")
        if value.startswith("TestRunner=")
    ]
    return strategies[-1] if strategies else None


def _sanitizer_policy(bzl_text):
    """Load the shared variant flags and package policies with a Python `struct` fixture."""
    scope = {"struct": lambda **fields: types.SimpleNamespace(**fields)}
    exec(compile(bzl_text, "sanitizer_variants.bzl", "exec"), scope)  # noqa: S102
    return scope["SANITIZER_VARIANTS"], scope["SANITIZER_VARIANT_PACKAGES"]


# Every kind of flag the asan and tsan configs may use. A flag of another kind fails the test, so a
# new kind is either mirrored in the variants or listed here with how it is handled.
_HANDLED = (
    "--config=latest_llvm",  # The variant inherits the invocation's toolchain instead.
    "--//build_defs:sanitizer=",  # The transition sets it to the variant's own sanitizer.
    "--//build_defs:enable_tracy=",  # Mirrored by the variant's `disable_tracy`.
    "--features=",
    "--copt=",
    "--linkopt=",
    "--strip=never",
    "--test_env=",  # Compared below, with its deliberate differences.
)

# How each variant's test environment differs from its config's `--test_env` flags, deliberately.
_ENV_DIFFERENCES = {
    "asan": {
        # Added: LeakSanitizer needs ptrace at exit, which the self-hosted lane's remote test
        # sandbox blocks, so leak detection is off in the variant. ASAN_SYMBOLIZER_PATH overrides
        # the config's pass-through with the runfiles placeholder that the variant launcher
        # resolves to the active execution toolchain's llvm-symbolizer.
        "added": {
            "ASAN_OPTIONS": "detect_leaks=0",
            "ASAN_SYMBOLIZER_PATH": "_donner_sanitizer/llvm-symbolizer",
        },
        # Dropped: the Vulkan loader option matters only to Geode tests, which have no sanitizer
        # variants.
        "dropped": {"VK_LOADER_DISABLE_DYNAMIC_LIBRARY_UNLOADING"},
    },
    "tsan": {
        # Added: append the runfiles placeholder for llvm-symbolizer while preserving the config's
        # halt_on_error and second_deadlock_stack options.
        "added": {
            "TSAN_OPTIONS": (
                "halt_on_error=1:second_deadlock_stack=1:"
                "external_symbolizer_path=_donner_sanitizer/llvm-symbolizer"
            ),
        },
        "dropped": set(),
    },
}


def _config_env(flags):
    """{name: value} of the `--test_env` flags; a pass-through flag maps to None."""
    env = {}
    for value in _values(flags, "test_env"):
        name, _, setting = value.partition("=")
        env[name] = setting if "=" in value else None
    return env


def _declared_tests(variants, source_rules, sanitizers=None, test_names=None, shard_count=None):
    """Run the package finalizer's declaration function against fixture rule metadata."""
    path = _runfile("build_defs/rules.bzl")
    tree = ast.parse(path.read_text(), filename=str(path))
    declaration = next(node for node in tree.body if isinstance(node, ast.FunctionDef)
                       and node.name == "_declare_sanitizer_variants")
    declared = []

    def fail(message):
        raise ValueError(message)

    scope = {
        "SANITIZER_VARIANTS": variants,
        "LINUX_ONLY_TAG": "ci-linux-only",
        "native": types.SimpleNamespace(existing_rules=lambda: source_rules,
                                        package_name=lambda: "fixture"),
        "select": lambda choices: choices["//build_defs:no_sanitizer_config"],
        "fail": fail,
        "_donner_sanitizer_test": lambda **attrs: declared.append(attrs),
    }
    module = ast.Module(body=[declaration], type_ignores=[])
    exec(compile(module, str(path), "exec"), scope)  # noqa: S102
    enabled = variants if sanitizers is None else sanitizers
    scope["_declare_sanitizer_variants"](enabled, test_names, shard_count)
    return declared


def _transition(variants, sanitizer, enable_tracy):
    """The settings the variant's transition returns for a caller with `enable_tracy`."""
    path = _runfile("build_defs/rules.bzl")
    tree = ast.parse(path.read_text(), filename=str(path))
    implementation = next(node for node in tree.body if isinstance(node, ast.FunctionDef)
                          and node.name == "_sanitizer_transition_impl")
    scope = {"SANITIZER_VARIANTS": variants}
    module = ast.Module(body=[implementation], type_ignores=[])
    exec(compile(module, str(path), "exec"), scope)  # noqa: S102
    settings = {"//command_line_option:%s" % name: [] for name in ("copt", "features", "linkopt")}
    settings["//build_defs:enable_tracy"] = enable_tracy
    return scope["_sanitizer_transition_impl"](settings, types.SimpleNamespace(sanitizer=sanitizer))


class SanitizerVariantsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        rc_text = _runfile(".bazelrc").read_text()
        cls.flags = _config_flags(rc_text)
        cls.rc_configs = _parse_rc_configs(rc_text)
        cls.variants, cls.packages = _sanitizer_policy(
            _runfile("build_defs/sanitizer_variants.bzl").read_text()
        )

    def test_every_variant_has_its_config(self):
        self.assertEqual(sorted(self.variants), sorted(self.flags))

    def test_every_config_flag_is_a_handled_kind(self):
        for name, flags in self.flags.items():
            for flag in flags:
                with self.subTest(sanitizer=name, flag=flag):
                    self.assertTrue(flag.startswith(_HANDLED), "unhandled flag kind: " + flag)

    def test_each_config_names_its_own_sanitizer(self):
        for name, flags in self.flags.items():
            with self.subTest(sanitizer=name):
                self.assertEqual([name], _values(flags, "//build_defs:sanitizer"))

    def test_variants_compile_and_link_as_their_configs_do(self):
        for name, variant in self.variants.items():
            with self.subTest(sanitizer=name):
                flags = self.flags[name]
                self.assertEqual(variant.copts, _values(flags, "copt"))
                self.assertEqual(variant.linkopts, _values(flags, "linkopt"))
                self.assertEqual(variant.features, _values(flags, "features"))
                self.assertIn("--strip=never", flags, "the transition sets strip=never too")
                self.assertIn("--config=latest_llvm", flags,
                              "the variant inherits the invocation's toolchain instead")

    def test_thread_sanitizer_config_builds_without_tracy(self):
        self.assertEqual(["false"], _values(self.flags["tsan"], "//build_defs:enable_tracy"))

    def test_variants_turn_tracy_off_where_their_configs_do(self):
        for name, variant in self.variants.items():
            config_disables = "false" in _values(self.flags[name], "//build_defs:enable_tracy")
            for caller in (True, False):
                with self.subTest(sanitizer=name, caller=caller):
                    result = _transition(self.variants, name, caller)
                    self.assertEqual(result.get("//build_defs:enable_tracy", caller),
                                     caller and not config_disables)

    def test_variant_environments_differ_from_their_configs_only_as_listed(self):
        for name, variant in self.variants.items():
            with self.subTest(sanitizer=name):
                config = _config_env(self.flags[name])
                difference = _ENV_DIFFERENCES[name]
                kept = {key: value for key, value in config.items()
                        if key not in difference["dropped"]}
                self.assertEqual(set(config) & difference["dropped"], difference["dropped"],
                                 "a listed drop is no longer in the config")
                self.assertEqual(kept | difference["added"], variant.test_env)


    def test_only_eligible_tests_get_variants(self):
        rules = {
            "plain": {
                "name": "plain",
                "kind": "cc_test",
                "tags": ["retained-tag"],
                "shard_count": 2,
            },
            "corpus": {"name": "corpus", "kind": "cc_test", "tags": ["fuzz_target"]},
            "manual": {"name": "manual", "kind": "cc_test", "tags": ["manual", "perf"]},
            "library": {"name": "library", "kind": "cc_library"},
        }
        tests = _declared_tests(self.variants, rules)
        self.assertEqual([test["name"] for test in tests], ["ci_asan_plain", "ci_tsan_plain"])
        for test in tests:
            self.assertIn("retained-tag", test["tags"])
            self.assertEqual(test["shard_count"], 2)

    def test_parallel_style_uses_only_the_native_thread_sanitizer(self):
        scheduler = self.packages["donner/base/tasks"]
        self.assertEqual(scheduler.sanitizers, ("asan", "tsan"))
        self.assertIsNone(scheduler.test_names)
        self.assertIsNone(scheduler.shard_count)

        style = self.packages["donner/svg/components/style"]
        rules = {
            name: {"name": name, "kind": "cc_test", "tags": []}
            for name in ("style_parallel_tests", "style_system_tests")
        }
        tests = _declared_tests(
            self.variants, rules, style.sanitizers, style.test_names, style.shard_count
        )
        self.assertEqual([test["name"] for test in tests], ["ci_tsan_style_parallel_tests"])
        self.assertEqual(tests[0]["dep"], ":style_parallel_tests")
        self.assertEqual(tests[0]["shard_count"], 4)
        self.assertEqual(tests[0]["tags"], ["sanitizer_tsan", "ci-linux-only"])
        self.assertEqual(tests[0]["target_compatible_with"], ["@platforms//os:linux"])

    def test_renderer_scheduler_options_use_only_the_native_thread_sanitizer(self):
        benchmarks = self.packages["donner/benchmarks"]
        rules = {
            name: {"name": name, "kind": "cc_test", "tags": []}
            for name in ("css_cascade_renderer_options_tests", "css_cascade_perf_tests_correctness")
        }
        tests = _declared_tests(
            self.variants, rules, benchmarks.sanitizers, benchmarks.test_names,
            benchmarks.shard_count
        )
        self.assertEqual([test["name"] for test in tests],
                         ["ci_tsan_css_cascade_renderer_options_tests"])
        self.assertEqual(tests[0]["dep"], ":css_cascade_renderer_options_tests")
        self.assertNotIn("shard_count", tests[0])
        self.assertEqual(tests[0]["tags"], ["sanitizer_tsan", "ci-linux-only"])

    def test_editor_render_worker_transitioned_test_uses_thread_sanitizer(self):
        editor = self.packages["donner/editor/tests"]
        rules = {
            "render_worker_tests": {
                "name": "render_worker_tests",
                "kind": "_donner_multi_transitioned_test",
                "tags": [],
                "shard_count": 4,
            },
            "other_editor_test": {
                "name": "other_editor_test",
                "kind": "_donner_multi_transitioned_test",
                "tags": [],
            },
        }
        tests = _declared_tests(
            self.variants, rules, editor.sanitizers, editor.test_names, editor.shard_count
        )
        self.assertEqual([test["name"] for test in tests], ["ci_tsan_render_worker_tests"])
        self.assertEqual(tests[0]["dep"], ":render_worker_tests")
        self.assertEqual(tests[0]["shard_count"], 2)
        self.assertEqual(tests[0]["tags"], ["sanitizer_tsan", "ci-linux-only"])

    def test_routing_tags_are_rejected_with_the_source_label(self):
        for tag in ("ci-linux-hardware-gpu-source", "perf", "local-gpu-isolated", "fuzz_soak"):
            with self.subTest(tag=tag):
                rules = {"example": {"name": "example", "kind": "cc_test", "tags": [tag]}}
                with self.assertRaisesRegex(ValueError, r"//fixture:example.*" + re.escape(tag)):
                    _declared_tests(self.variants, rules)

    def test_donner_base_registers_mutex_tsan_and_symbolizer_asan_tsan(self):
        base_policies = self.packages["donner/base"]
        self.assertIsInstance(base_policies, tuple)
        rules = {
            name: {"name": name, "kind": "cc_test", "tags": []}
            for name in ("mutex_tests", "sanitizer_symbolizer_tests", "base_tests")
        }
        declared = []
        for policy in base_policies:
            declared.extend(
                _declared_tests(
                    self.variants,
                    rules,
                    policy.sanitizers,
                    policy.test_names,
                    policy.shard_count,
                )
            )
        self.assertEqual(
            [test["name"] for test in declared],
            [
                "ci_tsan_mutex_tests",
                "ci_asan_sanitizer_symbolizer_tests",
                "ci_tsan_sanitizer_symbolizer_tests",
            ],
        )

    def test_worker_symbolizer_wrapper_matches_module_worker_root(self):
        module_text = _runfile("MODULE.bazel").read_text()
        match = re.search(r'^worker_root\s*=\s*"(/opt/donner/toolchains/[0-9a-f]+)"',
                          module_text, re.MULTILINE)
        self.assertIsNotNone(match, "worker_root assignment missing from MODULE.bazel")
        expected_binary = match.group(1) + "/llvm/bin/llvm-symbolizer"
        wrapper_text = _runfile("build_defs/worker_llvm_symbolizer.sh").read_text()
        self.assertIn(expected_binary, wrapper_text)

    def test_asan_runs_test_actions_locally_and_keeps_leak_detection(self):
        asan_sections = sorted(section for section, name in self.rc_configs if name == "asan")
        self.assertEqual(["build", "test"], asan_sections)
        self.assertEqual(["--strategy=TestRunner=local"], self.rc_configs.get(("test", "asan"), []))
        re_flags = _expand_test_flags("re", self.rc_configs)
        self.assertIsNone(_last_test_runner_strategy(re_flags))
        self.assertFalse(any("detect_leaks=0" in flag for flag in re_flags), re_flags)
        for config in _LEAK_CHECKING_ASAN_CONFIGS:
            with self.subTest(config=config):
                expanded = _expand_test_flags(config, self.rc_configs)
                self.assertEqual("local", _last_test_runner_strategy(expanded))
                self.assertFalse(any("detect_leaks=0" in flag for flag in expanded), expanded)


if __name__ == "__main__":
    unittest.main()
